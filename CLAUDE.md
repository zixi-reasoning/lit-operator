# CLAUDE.md

This file provides guidance to Claude Code (claude.ai/code) when working with code in this repository.

## What this repository is

LIT is a discrete iteration system `S = (X, F)`, `T = (S, d)`, `A(t+1) = F(A(t))` implemented as a static C11 library with two layers:

- the **CPU** (`src/lit.c`): one vCPU, a robot group of 128 compute clusters (lanes). The lanes share one PC and one instruction stream over a von Neumann memory bus; each lane owns `x0..x30`, SP, NZCV, DAIF, and SPSR_EL1, while the group has one halt bit and scalar EL1 `VBAR/ELR/ESR/FAR`;
- the **SoC** (`src/lit_soc.c`): RAM, an MMIO bus, a UART, a cycle timer, vCPU start/stop registers, a poweroff port, and a read-only identity block, wrapping the vCPU as a bare-metal machine. The production SoC composes 128 such vCPUs; the M0a template carries one.

The "machine" at the `M` layer is one vCPU; lane i's register file holds graph slot i. The library has no `main`, performs no host I/O, and uses no allocator. `tools/` holds runnable host-side checks.

`memory/` holds exported development notes (documentation only); `memory/README.md` explains the sync policy and indexes them. `docs/` and the `tools/` checks remain authoritative for behavior.

The LIT implementation is intentionally **C-only**. RTL/HDL, Verilog/SystemVerilog, test benches, the Makefile, and FPGA/chip tooling were deliberately removed; do not reintroduce them. The vendored `qemu/` directory is upstream QEMU 10.0.2 plus the LIT CPU target; treat the rest of that tree as third-party code and keep changes there limited to the LIT integration.

## Product mainline (2026-11-23)

The product target is a directly booted QEMU on an AMD APU R9 host: a recommended SoC with 8 GB RAM and 128 GB storage, QEMU VirtIO block/network/input devices, an Ubuntu Core install flow, and a boot menu choosing Fedora or the LIT machine. The ~5.4 GHz APU figure is a host/hardware target, not a LIT model constant.

This tree does **not** implement that target yet. It is now the C-only 128-M / 128-vCPU robot-group A64 SoC (M0a/M0b: each M is one vCPU with 128 lanes sharing one PC; the SoC composes 128 M), with a native 1 MiB fallback and a QEMU-owned 8 GiB fixed-UMA mapping (M0.4). The CPU now has EL0/EL1, a 4 KiB stage-1 MMU (`TTBR0/TTBR1`, `TCR`, `MAIR`, `SCTLR.M`), the Linux register ABI (x0..x3 ordinary; graph in shadow slots), IRQ/FIQ vectors for both ELs, WFI/WFE/SEV, the architected generic timer, per-vCPU banked GICv2, PSCI over SMC/HVC, a 16550 console page, LSE/CAS/LL-SC atomics, and a QEMU VirtIO-MMIO forwarding path. It now has GICv3 (distributor, redistributor, ICC system registers), a FP/SIMD compatibility subset with BF16 (BFCVT/BFCVTN/BFDOT/BFMLAL/BFMMLA), and no verified stock Linux boot. M2's native device is virtio-mmio version 2 with virtio-blk over four split queues, indirect descriptor tables, and feature negotiation (`VIRTIO_F_VERSION_1`, `SIZE_MAX`, `SEG_MAX`, `BLK_SIZE`, `INDIRECT_DESC`, `BLK_MQ`); QEMU supplies the product VirtIO devices (block, net, input, and the rest) through `sysbus` transports at `0x2_0001_0000`. `LitSoc` binds a host-owned RAM buffer up to `0x2_0000_0000` (8 GiB); QEMU maps the same 8 GiB and maps 128 QEMU vCPUs to 128 M (M0c), with one QEMU vCPU per M; guest `hello`/`broadcast`/`allharts` run. The CPU and host APIs use 64-bit addresses, and the QEMU target declares a 40-bit target physical/virtual address space. `-kernel` accepts an ELF64 AArch64 `ET_EXEC` demo or a raw arm64 Linux `Image`; the machine generates a DTB and loads an optional `-initrd`. A stock Linux boot is not verified in this tree. The pre-pivot "Linux last/optional" and "Q3 devices" roadmap text in `docs/` and `memory/` describes the old state; this section supersedes it for direction. The C-only rule above still governs this library; hardware and host tooling for the product track belong outside the library.

## Build and run

```sh
./sw/build.sh     # cc -std=c11 -Wall -Wextra -Werror -O2 on all units
./sw/clean.sh     # removes lib/, build/sw/, build/guest/, generated objects, .DS_Store
./tools/bench.sh  # builds and runs the hyperfine benchmark (requires hyperfine)
```

`build.sh` writes `lib/liblit.a` and `.dylib`/`.so` containing `lit.o`, `lit_soc.o`, and `lit_ooo.o`.

The vendored QEMU target builds separately; the Build section of `qemu/LIT.md` has the configure/ninja command, dependencies, macOS note, and the untracked build directory.

Link the library with no math library:

```sh
cc -std=c11 -Iinclude my.c lib/liblit.a
```

`tools/bench.sh` runs three modes: `broadcast` (shared program advancing all 128 lanes), `hamming` (weighted Hamming over 128 slots), and `both`.

There is **no test suite, no test runner, and no make**. Validate changes with the standalone programs:

```sh
# library-only checks (run ./sw/build.sh first)
cc -std=c11 -Wall -Wextra -Werror -O2 -Iinclude tools/group_check.c lib/liblit.a -o /tmp/group_check && /tmp/group_check
cc -std=c11 -Wall -Wextra -Werror -O2 -Iinclude tools/vm_check.c lib/liblit.a -o /tmp/vm_check && /tmp/vm_check
cc -std=c11 -Wall -Wextra -Werror -O2 -Iinclude tools/boot_demo.c lib/liblit.a -o /tmp/boot_demo && /tmp/boot_demo
cc -std=c11 -Wall -Wextra -Werror -O2 -Iinclude tools/ooo_check.c lib/liblit.a -o /tmp/ooo_check && /tmp/ooo_check
cc -std=c11 -Wall -Wextra -Werror -O2 -Iinclude tools/pillars_check.c lib/liblit.a -o /tmp/pillars_check && /tmp/pillars_check
cc -std=c11 -Wall -Wextra -Werror -O2 -Iinclude tools/addr_probe.c lib/liblit.a -o /tmp/addr_probe && /tmp/addr_probe
cc -std=c11 -Wall -Wextra -Werror -O2 -Iinclude tools/soc_ram_probe.c lib/liblit.a -o /tmp/soc_ram_probe && /tmp/soc_ram_probe
cc -std=c11 -Wall -Wextra -Werror -O2 -Iinclude tools/irq_check.c lib/liblit.a -o /tmp/irq_check && /tmp/irq_check
cc -std=c11 -Wall -Wextra -Werror -O2 -Iinclude tools/virtio_check.c lib/liblit.a -o /tmp/virtio_check && /tmp/virtio_check
cc -std=c11 -Wall -Wextra -Werror -O2 -Iinclude tools/atomic_check.c lib/liblit.a -o /tmp/atomic_check && /tmp/atomic_check
cc -std=c11 -Wall -Wextra -Werror -O2 -Iinclude tools/timer_check.c lib/liblit.a -o /tmp/timer_check && /tmp/timer_check
cc -std=c11 -Wall -Wextra -Werror -O2 -Iinclude tools/gic_check.c lib/liblit.a -o /tmp/gic_check && /tmp/gic_check
cc -std=c11 -Wall -Wextra -Werror -O2 -Iinclude tools/timer_gic_check.c lib/liblit.a -o /tmp/timer_gic_check && /tmp/timer_gic_check
cc -std=c11 -Wall -Wextra -Werror -O2 -Iinclude tools/excl_check.c lib/liblit.a -o /tmp/excl_check && /tmp/excl_check
cc -std=c11 -Wall -Wextra -Werror -O2 -Iinclude tools/el0_check.c lib/liblit.a -o /tmp/el0_check && /tmp/el0_check
cc -std=c11 -Wall -Wextra -Werror -O2 -Iinclude tools/mmu_check.c lib/liblit.a -o /tmp/mmu_check && /tmp/mmu_check
cc -std=c11 -Wall -Wextra -Werror -O2 -Iinclude tools/linux_mode_check.c lib/liblit.a -o /tmp/linux_mode_check && /tmp/linux_mode_check
cc -std=c11 -Wall -Wextra -Werror -O2 -Iinclude tools/linux_compat_check.c lib/liblit.a -o /tmp/linux_compat_check && /tmp/linux_compat_check
cc -std=c11 -Wall -Wextra -Werror -O2 -Iinclude tools/psci_check.c lib/liblit.a -o /tmp/psci_check && /tmp/psci_check
cc -std=c11 -Wall -Wextra -Werror -O2 -Iinclude tools/uart16550_check.c lib/liblit.a -o /tmp/uart16550_check && /tmp/uart16550_check
cc -std=c11 -Wall -Wextra -Werror -O2 -Iinclude tools/gic_linux_check.c lib/liblit.a -o /tmp/gic_linux_check && /tmp/gic_linux_check
cc -std=c11 -Wall -Wextra -Werror -O2 -Iinclude tools/gicv3_check.c lib/liblit.a -o /tmp/gicv3_check && /tmp/gicv3_check
cc -std=c11 -Wall -Wextra -Werror -O2 -Iinclude tools/virtio_mq_check.c lib/liblit.a -o /tmp/virtio_mq_check && /tmp/virtio_mq_check
cc -std=c11 -Wall -Wextra -Werror -O2 -Iinclude tools/fpsimd_check.c lib/liblit.a -o /tmp/fpsimd_check && /tmp/fpsimd_check

# guest demos (rebuild guest images only after a guest/ change)
./guest/build.sh
cc -std=c11 -Wall -Wextra -Werror -O2 -Iinclude tools/elf_demo.c lib/liblit.a -o /tmp/elf_demo && /tmp/elf_demo
cc -std=c11 -Wall -Wextra -Werror -O2 -Iinclude tools/broadcast_demo.c lib/liblit.a -o /tmp/broadcast_demo && /tmp/broadcast_demo
cc -std=c11 -Wall -Wextra -Werror -O2 -Iinclude tools/allharts_demo.c lib/liblit.a -o /tmp/allharts_demo && /tmp/allharts_demo
```

`guest/build.sh` prefers an AArch64 ELF-targeting GCC toolchain (Homebrew: `aarch64-elf-gcc`). If it is absent and `clang` + `ld.lld` are installed, the script generates a local wrapper that drops clang-unsupported `-ffixed-xN` flags; the objdump gate still proves `x0..x3` are untouched. If the tool names differ, set the `AARCH64_ELF_{GCC,LD,OBJCOPY,OBJDUMP}` variables at the top of the script. It cross-compiles the guest C with `x0..x3` fixed, disassembles every compiled guest object except `graph.S` to prove those registers are unused, links, and emits `build/guest/hello.elf`, `broadcast.elf`, and `allharts.elf` plus `.bin`.

`group_check` is the M0a gate: it pins `sizeof(M) = 127,800` and checks shared PC/group halt, all-lane issue, per-lane registers/flags/CSEL, uniform and divergent branches (EC `0x00`, ISS 0, ELR = the branch word), indirect-target agreement, per-lane memory scatter, last-lane-wins, first-lane data abort (EC `0x25`, lane FAR), per-lane SPSR/ERET, one-step collapse, and two M instances with cycles open simultaneously; it must print `3530 checks, 0 failures` and `M0a status: MET`. `vm_check` runs the core and SoC checks (currently 2437 checks, 0 failures, `sizeof(M) = 127,800`). `soc_ram_probe` is the M0.2/M0.3 external-RAM gate updated for the 128-M M0b template: it runs 198 checks over the native fallback, the attach rejection matrix, a 2 MiB host buffer with real fetch/data/MMIO use, runtime ELF limits, detach/init semantics, two instances, the device bases at the 8 GiB boundary, syscon `HARTS = LIT_SOC_VCPUS = 128`, live vCPU-1 start/stop words, and (when the host can reserve 8 GiB) the exact attach cap; it must print `198 checks, 0 failures`, `M0.3 status: MET`, and `M0.2 status: MET` and exit 0, or, on a host that cannot reserve 8 GiB, skip the exact-cap branch, print both status lines with the SKIPPED note, and exit 77; any failed check is `M0.3 status: NOT MET` and `M0.2 status: NOT MET` with exit 1, so the skip never masks a failure. `irq_check` is the M1 IRQ/FIQ/WFI gate: IRQ/FIQ vectors at `VBAR_EL1 + 0x280/0x300`, ELR/SPSR/DAIF save and `ERET`, group mask deferral, WFI parking, the GICv2 distributor/CPU interface, and the MMIO timer compare PPI; it must print `82 checks, 0 failures` and `M1 status: MET`. `timer_check` is the architected-timer/WFE gate: `CNTFRQ_EL0`, `CNTPCT_EL0`, `CNTVCT_EL0`, physical and virtual `TVAL/CTL/CVAL`, ISTATUS, the level IRQ path, WFI wake, and SEV/WFE event semantics; it must print `29 checks, 0 failures` and `M1 timer status: MET`. `gic_check` drives the MMIO page as two different vCPUs and proves banked enable/pending/active/priority, independent GICC CTLR/PMR, global GICD CTLR, and a timer PPI that reaches only its owner; it must print `43 checks, 0 failures` and `M1 GIC status: MET`. `timer_gic_check` is the end-to-end path: a guest arms `CNTP_CVAL/CTL`, enters WFI, receives the timer through the GIC, reads IAR, writes EOIR, disables the timer, and returns with ERET; it must print `12 checks, 0 failures` and `M1 timer+GIC status: MET`. `virtio_check` is the M2 virtio-blk gate: virtio-mmio version 2 identity/features, a split virtqueue, virtio-blk read/write through the device, status/used-ring updates, the GIC IRQ line, and a host-owned block image attached with `lit_soc_attach_disk` (capacity follows the image; detach restores the inline 4 KiB disk); it must print `194 checks, 0 failures` and `M2 status: MET`. `atomic_check` covers the LSE arithmetic family (`LDADD/LDCLR/LDEOR/LDSET/LDSMAX/LDSMIN/LDUMAX/LDUMIN/SWP`) at 8/16/32/64-bit with per-lane old-value returns and prints `72 checks, 0 failures`, `M3 atomics status: MET`. `excl_check` covers `CAS` and the `LDXR/STXR` (plus `LDAXR/STLXR`) exclusive monitor at 8/16/32/64-bit; a store by any lane invalidates matching monitors; it prints `17 checks, 0 failures`, `M3 CAS/LL-SC status: MET`. `el0_check` exercises ERET to EL0, `CurrentEL`, `SP_EL0`, SVC through `VBAR_EL1 + 0x400`, and ERET back to EL1 (`11 checks`). `mmu_check` builds three-level 4 KiB page tables, enables `SCTLR.M`, checks TTBR0/TTBR1 translation, translation/permission/UXN faults, and the EL0 data-abort vector (`26 checks`). `linux_mode_check` proves x0..x3 stay ordinary A64 registers while the graph advances in shadow slots (`15 checks`). `linux_compat_check` covers Linux-mode RAZ/WI system registers, DC/IC/TLBI no-ops, `MSR DAIFSet/DAIFClr`, and `SPSel` (`8 checks`). `psci_check` covers `PSCI_VERSION`, `CPU_ON`, and `SYSTEM_OFF` over SMC (`6 checks`). `uart16550_check` covers the Linux 8250 register file (`32 checks`). `gic_linux_check` covers GICD TYPER/IIDR, group/active/config, SGIR, IAR/EOIR/DIR, and GICC identity/APR (`24 checks`). `gicv3_check` drives the GICv3 distributor, per-vCPU redistributor, and ICC system registers end to end (`45 checks`, `GICv3 status: MET`). `virtio_mq_check` covers the four queues, indirect descriptors, and feature negotiation (`88 checks`, `VirtIO MQ status: MET`). `fpsimd_check` covers scalar S/D arithmetic, FMOV, Q/D/S load/store, vector integer ADD/SUB/AND/ORR/EOR, and the BF16 subset (`80 checks`, `FP/SIMD subset: MET`). Still not implemented: full AdvSIMD beyond that compatibility subset, the wider virtio device family, and a verified stock Linux boot. Do not describe the gate suite as a verified booted Linux platform. `boot_demo` loads a hand-encoded A64 robot-group image into RAM: all 128 lanes run the same program, write one UART byte each (128 identical bytes), and power off with exit code `0x600D` after 7 cycles. `elf_demo` loads `build/guest/hello.elf` and checks its console, exit code, and graph state; it now prints `elf guest: boot / hart 1: online / graph: v 1 -> 0 / elf: ok`, exit `0x600D`, and passes. `broadcast_demo` loads the one-vCPU/128-lane `broadcast.elf` and checks the 128 ring edges; it passes with `broadcast: vcpu group / 128 lanes online / ring live / ok`. `allharts_demo` attaches 64 MiB, loads `allharts.elf`, starts vCPUs 1..127, and passes with `allharts: vcpu 0 / 128 vcpus online / ok` and exit `0x600D`. The guest ABI was rebased for M0b: `TPIDRRO_EL0` is the per-lane id, `lit_graph_v` is a per-lane array, lane 0 alone drives the UART via a CSEL (no per-lane branch), and `broadcast.c` is one vCPU's 128-lane ring. `pillars_check` runs one machine sequence that exercises the three architectural claims every cycle — broadcast over 128 lanes, the dynamic per-lane graph move, weighted Hamming — plus per-lane src reconnection and one-step collapse, and checks 1043 assertions with 0 failures. Out-of-order issue is no longer part of the M cycle; `ooo_check` still checks the standalone `lit_ooo` module. The QEMU target was built here with `qemu/configure --target-list=lit-softmmu --enable-plugins --disable-docs && ninja -C build qemu-system-lit contrib-plugins`: `qemu/build/qemu-system-lit` exists, `-M lit-soc` is the default machine, `-accel tcg` is the only accelerator, and all twelve `qemu/build/contrib/plugins/lib*.so` files are built. M0c/M0.4 are done: the machine creates 128 QEMU vCPUs, each maps to one 128-lane `M`, and the board binds a QEMU-owned 8 GiB RAM region to `LitSoc`; `-m` is fixed at 8 GiB. Acceptance runs with `-smp 128`:
- `hello.elf` -> `elf guest: boot / hart 1: online / graph: v 1 -> 0 / elf: ok`, 55 serial bytes, process status 13 (low byte of `0x600D`);
- `broadcast.elf` -> `broadcast: vcpu group / 128 lanes online / ring live / ok`, 85 bytes, status 13;
- `allharts.elf` -> `allharts: vcpu 0 / 128 vcpus online / ok`, 57 bytes, status 13.
QEMU plugins work: `libhotblocks.so` with `-d plugin -D /tmp/lit-plugin.log` prints the translated-block table; `qemu_plugin_outs` writes through QEMU's plugin log. The official guest toolchain is still the GCC cross compiler; the clang/lld path is a local workaround, not the documented ABI toolchain.

Useful invariants:

- a one-hot ring `m_graph_set_edge(&m, i, (i+1)%LIT_N, 1)` with `V[0] = 1` moves the 1 to slot 127 in one `m_step()` and reports distance 2, `done = 1`;
- `tools/addr_probe.c` attaches 8 GiB and executes high-PC A64 above 4 GiB; it must print `M0.1 status: MET` and exit 0 (77 is a host SKIP), and its M0.3 line must report `MET` after the M0.3 move (informational; it does not change the exit status);
- `lit_soc_attach_ram` accepts only host buffers that are 4 KiB aligned in pointer and size, at least 1 MiB, and at most `LIT_SOC_RAM_ATTACH_MAX = 0x2_0000_0000`; a second attach while one is live returns `LIT_SOC_RAM_BUSY`; all rejections leave the binding unchanged;
- `sizeof(M) = 127,800`; `sizeof(LitSoc) = 17,486,000` (about 16.7 MiB). Both must live in static/global storage.
- a mixed branch predicate or mixed indirect target is a group control-divergence fault; it is not a per-lane branch and does not create per-lane PCs.

## Architecture

The public surface is `include/lit.h`, `include/lit_soc.h`, `include/lit_ooo.h`, and `include/lit_mmio.h`; the implementation is `src/lit.c`, `src/lit_soc.c`, and `src/lit_ooo.c`. Read them before changing semantics.

### Machine state (`M`)

`M` contains `x[128][32]` uint64 lane registers, `sp[128]` (SP_EL1), `sp_el0[128]` (SP_EL0), per-lane `nzcv/daif/spsr/lane_id`, one shared `uint64_t pc`, group `halted/done`, one `irq_state`, one `uint32_t id`, per-lane `excl_addr/excl_valid`, the architected timer, the Linux-mode shadow graph (`linux_mode`, `g_v/g_src/g_gain/g_weight`), the per-lane 128-bit vector register file (`v[128][32][2]`, `fpcr/fpsr`), per-vCPU GICv3/ICC state, scalar EL/MMU/PSCI state (`el`, `spsel`, `sctlr/tcr/ttbr0/ttbr1/mair/contextidr/cpacr/tpidr_el0/tpidr_el1`, `psci` callback), the 16 KiB `prog[]` window, memory bus and fetch-window state, scalar `vbar/elr/esr/far`, and a per-M `LitCycle` snapshot. It is 127,800 bytes and must stay in static/global storage, never on the stack.

- The 128 lanes run the same instruction stream under one PC. Each lane has its own registers, SP, NZCV, DAIF, and SPSR_EL1; there is no per-lane PC, early halt, or wait.
- There is no register-file-only limitation any more: data lives in attached RAM. Without RAM the CPU keeps the legacy program-only mode.
- Register 31 is SP as an add/subtract-immediate or load/store base register and XZR (reads 0, writes discarded) elsewhere; `sp[lane]` is a separate field.
- EL0 and EL1 are implemented; there is no EL2/EL3. FP/SIMD is a compatibility subset (scalar S/D, Q/D/S access, vector integer ops, BF16), not full AdvSIMD. Async IRQ/FIQ, WFI/WFE, and the architected generic timer are implemented; the timer's level is routed through the GIC as a PPI. `MPIDR_EL1` returns `0x40000000 | vcpu_id`, the same value in every lane of one M. `TPIDRRO_EL0` is read-only per-lane identity `0..127`; the guest ABI uses it for lane-aware graph reads and lane-0 UART output.

### Group control flow

All lanes issue every instruction; there is no lane-mask/predication state in M0a. Data instructions execute lane 0..127 in fixed order, so a same-address store leaves lane 127's value and a data abort at lane k stops lanes k+1..127 while earlier lane effects stand (the group records that lane's FAR/ESR). `B.cond`, `CBZ`, and `CBNZ` are taken only when every lane's predicate is true and not taken only when every predicate is false; `BR/BLR/RET` require every lane to produce the same target. A mixed condition or target raises a synchronous control-divergence fault: EC `0x00` (Unknown reason), ISS 0, ELR = the branch word. Without a usable `VBAR_EL1` the group halts and records nothing. There is no reconvergence stack and no per-lane PC. `SVC`, `BRK`, undefined words, fetch aborts, and data aborts are group events; `ELR/ESR/FAR` are scalar, `SPSR_EL1`/`DAIF` are per-lane. `ERET` restores each lane's PSTATE from its own SPSR and the shared PC from scalar `ELR_EL1`.

Async IRQ/FIQ are also group events, taken at an instruction boundary. From EL1 the IRQ vector is `VBAR_EL1 + 0x280` and FIQ `+0x300`; from EL0 they are `+0x480`/`+0x500`. `ELR_EL1` is the PC of the instruction that has not issued, each lane saves its own SPSR, and DAIF is masked in every lane. The group takes the interrupt only when every lane has the matching I/F bit clear; a mixed mask defers it. `WFI` parks until an IRQ/FIQ is pending; `WFE` also wakes on a posted `SEV`. `m_set_irq`/`m_set_fiq` are level-sensitive vCPU inputs; the GIC drives them, and the timer level enters through its per-vCPU GIC bank. The timer is level-sensitive, so exception entry does not clear it. GICv3 and the FP/SIMD/BF16 subset are implemented; a verified stock Linux boot is not. EL0/MMU and PSCI are implemented.

### Von Neumann memory

This is **not** a Harvard machine. With RAM attached (`m_attach_memory`), the PC is a real address into that RAM. Instructions are fetched from RAM; `prog[]` is a 16 KiB instruction window/cache:

- `fetch_word` refills the window from RAM whenever the PC leaves `[icache_base, icache_base + 16 KiB)`, with `icache_base = pc & ~0x3FFF`;
- a store into the window invalidates it (`m_mem_write` and the SoC loader both clear `icache_valid`), so self-modifying code is coherent with normal one-cycle visibility;
- a store into RAM and a fetch both go through the same address space. Do not describe this as Harvard and do not split code and data into separate windows.

Without RAM, PC is an offset into `prog[]` (legacy mode). `m_load_program` writes attached RAM as well as the window when RAM is present.

### Load/store and exceptions

Implemented memory words: unsigned scaled imm12 `LDR/STR`, unscaled/pre/post imm9 `LDUR/STUR`, register-offset forms with LSL/UXTW/SXTW/SXTX index options (the S bit scales by the access size), `LDR/STR` literal, `LDP/STP` (including `LDPSW`), signed byte/half/word loads (`LDRSB/LDRSH/LDRSW`), 8/16/32/64-bit access, SP as base when Rn=31, byte-accurate unaligned RAM. `PRFM` is a no-op because there are no data caches. LSE atomics `LDADD/LDCLR/LDEOR/LDSET/LDSMAX/LDSMIN/LDUMAX/LDUMIN/SWP`, `CAS`, and `LDXR/STXR` (`LDAXR/STLXR`) are implemented for 8/16/32/64-bit. A store by any lane invalidates every lane's exclusive monitor for that address, so same-address LL/SC follows lane order. Stage-1 4 KiB MMU translation is applied to data and fetch when `SCTLR.M` is set; `mmu_check` covers TTBR0/TTBR1, translation/permission/UXN faults, and EL0 data aborts. Reserved/unallocated encodings halt unless Linux mode's compatibility fallback is active.

EL1 synchronous exceptions use the vector at `VBAR_EL1 + 0x200`. The vCPU stores scalar `VBAR_EL1`, `ESR_EL1`, `ELR_EL1`, `FAR_EL1` and per-lane `SPSR_EL1`/`DAIF`. EC values: `0x15` SVC, `0x25` data abort, `0x21` instruction abort, `0x00` undefined or control divergence, `0x3C` BRK. DFSC `0x05` is a translation fault (unmapped MMIO, out-of-RAM access, or a bus reject); `0x21` is a PC alignment fault; data-abort ISS bit `0x40` means write. `ERET` restores the shared PC from `ELR_EL1` and each lane's NZCV/DAIF from its own SPSR. If `VBAR_EL1` is 0 or misaligned, the group halts and does **not** record ESR/ELR/FAR — this preserves the legacy contract.

### Graph in the register file

The graph is not a second state array. Lane i's `x0..x3` are slot i:

```text
x0 V     x1 src     x2 gain     x3 weight
```

`x4..x30` remain ordinary A64 scratch. Slot sources are masked to the low 7 bits. Each slot has exactly one in-edge: `m_step()` snapshots V and `x3`, computes every `V_next[i] = oldV[src[i]] * gain[i]`, issues one shared A64 instruction on all 128 lanes, then commits `V_next` to `x0` in every lane and accumulates weighted Hamming into `m->distance`. There is no summation, combine rule, XOR, or product mode.

**Reconnection is automatic and must stay automatic.** Writing `x1`/`x2` in ordinary A64 code changes the graph rule for the next cycle; there is no enable bit, mode switch, MMIO graph page, or host "commit" call. `x0..x3` stay reserved for the graph even in the SoC ABI.

- The graph owns `x0`: an A64 write to `x0` is visible to that instruction but overwritten by the commit.
- A64 writes to `x1`/`x2` reconnect the graph on the **next** cycle.
- Group halt is one flag: a group halted at the cycle boundary opens no cycle, raises `done`, and commits no transition. A group that halts during the cycle still commits that cycle's transition, then `done` rises. The graph commit is global over all 128 slots in every committed cycle; a collapse `F` reaches the collapsed state in one step. `m_step()` returns immediately once `done`.
- The cycle snapshot lives in `m->cycle`, not in static globals: two `M` instances may have cycles open simultaneously. `m_step()` is still not safe to call concurrently on one `M`, because that M's register file and 16 KiB fetch window are shared.
- A VMM can split one cycle with `m_cycle_begin`, `m_cycle_step` (the group's one issue; repeated calls ignored), and `m_cycle_commit` (issues if not yet issued, then commits); the result must equal `m_step` exactly.
- vCPU lifecycle is `m_vcpu_reset` (clears all 128 lanes, including graph `x0..x3`, plus scalar EL1 state), `m_vcpu_start` (wake at an entry, keep registers), `m_vcpu_stop`, and `m_vcpu_running`. `m_set_vcpu_id`/`m_get_vcpu_id` set the MPIDR identity. There is no `m_running_count`.
- `lit_soc_boot` installs the identity map (`src=i`, `gain=1`, `weight=1`) and seeds `V[0] = 1` in the one vCPU, so the canonical one-hot state survives.

### Out-of-order control layer

`include/lit_ooo.h` and `src/lit_ooo.c` implement issue control as a standalone finite-state machine: `LitOpState { READY, ISSUE, EXEC, COMMIT }`, predecessor count `p_i`, deterministic lowest-index issue, in-order commit, and external holds for predecessors outside the window. It is no longer wired into the M cycle: the robot group shares one PC, so there is nothing to reorder inside a vCPU, and `lit_ooo` remains a process-wide static module that an `M` path must not call concurrently. Out-of-order is a secondary modern-CPU adaptation, not an architectural claim and not part of the group contract. `tools/ooo_check.c` is its gate. A future multi-instruction window (or the 128-vCPU scheduling layer) may widen this module; do not add a mode bit or route it through MMIO, and do not silently change the one-group-issue-per-cycle contract without updating the ISA/VM docs and checks.

### A64 implementation

`lit_a64_*` functions are pure encoders that build real ARMv8-A words. `exec_lane()` decodes by mask, not by a private format; `vcpu_issue_one()` adds the group decisions (HLT, SVC/BRK/ERET, branches, divergence, the lane loop). Keep encodings official and unsupported/reserved words halting — never give a word a private meaning.

- Invalid PC or branch target (misaligned or outside the RAM/window) halts the group; with RAM attached, the target must stay below `mem_size`.
- `BL`/`BLR` writes x30 in every lane before validating the target; on a bad or divergent target the link write stands and only the shared PC freezes.
- W-form writes clear the upper 32 bits. Division by zero returns 0.
- FP/SIMD words cover scalar S/D arithmetic, FMOV between GPR and FP, Q/D/S load/store, vector integer ADD/SUB and bitwise AND/ORR/EOR, and the BF16 instructions; the full AdvSIMD space is not claimed. `ID_AA64PFR0_EL1` advertises FP/AdvSIMD and `ID_AA64ISAR1_EL1` advertises FEAT_BF16.
- `m_load_program` preserves lane register contents, resets PC/halt/done; call `m_clear` first for a cold start. `m_reset` resets only the shared PC, group halt, `done`, and any open cycle. `m_broadcast` installs a one-word program. `m_graph_init` writes only each lane's `x0..x3`, leaving scratch registers alone.

### SoC wrapper (`LitSoc`)

`include/lit_soc.h` defines the machine: a native 1 MiB flat RAM fallback at 0, optional host-attached RAM up to `0x2_0000_0000` (8 GiB), and MMIO at `0x2_0000_0000`:

| Base | Device |
|---|---|
| `0x0000_0000` | RAM (native 1 MiB fallback, little-endian; larger host buffers attach below the MMIO window) |
| `0x2_0000_0000` | UART: RBR/THR `+0x00`, LSR `+0x04`, CR `+0x08` |
| `0x2_0000_1000` | timer: 64-bit time `+0x00`, HZ `+0x08`, ticks/step `+0x0C`, compare `+0x10`, control/ISTATUS `+0x18/+0x1C`; compare drives GIC PPI 30 |
| `0x2_0000_2000` | vCPU start/stop, 128 words, one per vCPU; all 128 words are live in M0b (writing nonzero starts that vCPU, zero stops it) |
| `0x2_0000_3000` | poweroff; the written value is the exit code |
| `0x2_0000_4000` | syscon: magic `LIT1`, vCPUs (`LIT_SOC_VCPUS = 128` in M0b), RAM size, version 7, image limit, HZ (the RAM and image-limit words follow the active binding; a 4-byte read is the low word, an 8-byte read the full 64-bit value) |
| `0x2_0000_5000` | GICv2 distributor (32 lines; TYPER/IIDR/group/active/config/SGIR) |
| `0x2_0000_6000` | GICv2 CPU interface, 8 KiB (CTLR, PMR, IAR, EOIR, DIR, APR, IIDR; banked per vCPU) |
| `0x2_0000_8000` | LIT virtio-mmio v2, virtio-blk with four split queues, indirect descriptors, feature negotiation, 4 KiB inline or host-backed disk, GIC PPI 31 |
| `0x2_0000_9000` | 16550-compatible console page for Linux's 8250 driver |
| `0x2_0001_0000` | QEMU-owned virtio-mmio transports 0..7, forwarded through the external bus |
| `0x2_0002_0000` | GICv3 distributor, 64 KiB (64 lines; SGIs/PPIs banked, SPIs 32..63 shared) |
| `0x2_0010_0000` | GICv3 redistributor, 128 × 128 KiB (16 MiB; per-vCPU SGI/PPI state and ICC windows) |

RAM seam: `lit_soc_attach_ram(soc, ram, size)` binds a host-owned, writable, 4 KiB-aligned buffer with `1 MiB <= size <= LIT_SOC_RAM_ATTACH_MAX` (`0x2_0000_0000`); it rebinds `m_attach_memory`, invalidates the fetch window, touches no hart or device state, and does not boot. The SoC never allocates, clears, or frees the buffer; it belongs to the host until detach, `lit_soc_init`, or exit. `lit_soc_detach_ram` and `lit_soc_init` restore the inline fallback without touching the host buffer; `lit_soc_boot` preserves a live attachment. A second attach while one is live returns `LIT_SOC_RAM_BUSY`; every rejection leaves the previous binding unchanged. `lit_soc_ram`, `lit_soc_ram_size`, and `lit_soc_image_limit` expose the active binding, and zeroed/hand-built instances normalize to the fallback. Attach is a stop-the-machine operation: no split cycle may be open, and the host must boot again after a size change so stacks and PCs are recomputed.

Boot policy: `lit_soc_boot(soc, entry)` cold-boots the vCPU, starts the robot group at the one shared `entry`, sets every lane's `sp[l] = ram_size - l*2048`, installs the identity one-hot graph, and resets devices. Images must end at or below `lit_soc_image_limit(soc)` (the bottom of the native stack pool; `0x40000` for the 1 MiB fallback); the pool reserves 3 per-vCPU regions of 256 KiB each, and a full 8 GiB binding supports all 128 vCPUs. The syscon RAM and image-limit fields report the active values: a 4-byte read returns the low 32 bits and an 8-byte read at the same offset returns the full 64-bit value, so the 8 GiB cap is representable.

The host loads bytes/words (`lit_soc_load`, `lit_soc_load_words`), runs (`lit_soc_run`) or drives the same cycle in phases (`lit_soc_cycle_begin`, `lit_soc_cycle_step(soc, v)` per vCPU, `lit_soc_cycle_commit`; the timer advances once per commit), drains or injects console bytes through the UART rings, and controls the vCPU through the host API. Poweroff halts the group and makes `lit_soc_run` return `LIT_SOC_RUN_EXITED`. A guest writes any vCPU start/stop word to start or stop that vCPU; all 128 words are live in M0b. A vCPU cannot usefully start itself mid-instruction (its PC write would be overwritten by the cycle's commit).

`include/lit_mmio.h` holds the board contract shared by host and guest (RAM/stack/image-limit constants, MMIO bases and offsets, timer HZ, hart entry macro, syscon fields).

### QEMU integration

QEMU has no out-of-tree CPU execution backend. The product path is to register LIT as a real QEMU CPU target and machine (`lit-softmmu`, `lit-cpu`, `lit-soc`) through a QEMU source patch/branch, not as a PCI/MMIO lane device or plugin. A device host is explicitly rejected: this is a 128-vCPU CPU/SoC, not a smart peripheral.

The LIT machine creates eight QEMU `virtio-mmio` transports at `0x2_0001_0000` and forwards unclaimed MMIO through `lit_soc_set_external_bus` into QEMU's address space. QEMU device IRQs drive GICv3 SPIs 32..39 and the legacy GICv2 PPIs 16..23 for vCPU 0. Use ordinary `-device virtio-blk-device,drive=...`, `virtio-net-device`, etc.; the product's disk/network/input stack is QEMU's VirtIO, not a second device model in the library. `-kernel` accepts either an AArch64 ELF (LIT demo guests) or a raw arm64 Linux `Image`; for a raw Image the machine builds a flattened device tree (memory, 128 CPUs, PSCI, GICv3, timer, 16550, eight virtio-mmio nodes), loads `-initrd` when present, boots in Linux register mode, and passes the DTB in x0. The DTB builder is `qemu/hw/lit/lit-dtb.c`. A stock Linux boot has not been verified in this tree; the gates cover the CPU/SoC requirements. The QEMU 10.0.2 source tree is vendored under `qemu/` in this repository; `qemu/hw/lit/model/` symlinks back to `src/` and `include/`, and QEMU build output stays untracked. M0c/M0.4 are implemented: the machine creates 128 QEMU vCPUs, each maps to one 128-lane `M`, the board binds a QEMU-owned 8 GiB RAM region to `LitSoc`, and `-m` is fixed at 8 GiB. The Q2 barrier remains the cycle boundary: every running vCPU arrives, each steps its own M, the last arrival commits all M; harts started by a guest join the next cycle. `QEMU_ARCH_LIT` is bit 24. Acceptance with `-smp 128`: `hello.elf` (55 bytes, status 13), `broadcast.elf` (85 bytes, status 13), and `allharts.elf` (57 bytes, status 13) all print the expected transcripts. QEMU TCG plugins are built; `libhotblocks.so` with `-d plugin -D /tmp/lit-plugin.log` prints translated-block statistics. The full staged plan is in `docs/en/qemu.md` and `docs/cn/qemu.md`; keep the native `lit_soc_*` runner as the reference for transcripts, exit codes, and exact ticks.

### ELF images and guest C

`lit_soc_load_elf(soc, image, size, &entry)` accepts ELF64 little-endian AArch64 `ET_EXEC`. It validates the header and program-header table, then validates **every** `PT_LOAD` before writing RAM, so a rejected image leaves memory untouched. Each segment must fit below `lit_soc_image_limit(soc)`; `p_memsz` bytes are zeroed and `p_filesz` copied (so `.bss` needs no file space). Non-`PT_LOAD` headers are ignored. It clears `icache_valid`, returns `e_entry` and does not boot; call `lit_soc_boot` afterwards.

`guest/` is the freestanding guest SDK and is deliberately **not** a C library:

- `guest/include/lit_guest.h` — MMIO, UART console, timer, hart start/stop, poweroff, `hlt`/`nop`, and graph access prototypes;
- `guest/crt0.S` — `_start`: fallback stack check, `bl main`, poweroff 0 if `main` returns;
- `guest/graph.S` — the only guest code allowed to name `x0..x3`;
- `guest/linker.ld` — flat image at 0x10000 below the stack area;
- `guest/hello.c`, `guest/broadcast.c`, `guest/allharts.c`, and `guest/build.sh` — demo guests and build/gate. `broadcast.c` is one vCPU/128-lane ring; `allharts.c` starts all 128 vCPUs. The M0b guest ABI uses `TPIDRRO_EL0` for the per-lane id, `lit_graph_v[LIT_N]` for per-lane graph reads, and lane 0 alone drives the UART via a CSEL; `MPIDR_EL1` identifies the vCPU and is used by `allharts.c`. `hello`, `broadcast`, and `allharts` all pass natively and in QEMU.

The guest C ABI is **not AAPCS**. AAPCS assigns arguments to `x0..x7` and returns in `x0`, which collide with the graph. Therefore out-of-line guest functions are `void f(void)`, data goes through globals, and argument-taking helpers are `static inline __attribute__((always_inline))`. `guest/build.sh` passes `-ffixed-x0..x3` and fails if any compiled guest object (except `graph.S`) mentions those registers.

## Conventions

- Keep the model minimal: `S=(X,F)`, `T=(S,d)`, iteration, weighted Hamming. Do not add deep learning, backpropagation, attention, SAT solvers, or large dependencies.
- Pure C11, static/global state, no `malloc`/`calloc`/`free`, no build system.
- Guest C keeps the restricted `void(void)` ABI; only `guest/graph.S` may name `x0..x3`. The build gate must keep rejecting compiled code that steals a graph register.
- The ELF loader validates every `PT_LOAD` before touching RAM and never loads above `lit_soc_image_limit(soc)`.
- Comments are MIT-undergraduate-style English.
- `docs/en/` and `docs/cn/` mirror each other (`architecture.md`, `lit.md`, `isa.md`, `vm.md`, `qemu.md`); keep both in sync when changing documented behavior. `README.md` is Chinese (the default GitHub view); the English reference lives under `docs/en/`. Keep the README's sizes, feature list, and check counts in sync with the docs.
- When `sizeof(M)` or the SoC layout changes, update the documented numbers and the smoke-check invariant in the same change.
