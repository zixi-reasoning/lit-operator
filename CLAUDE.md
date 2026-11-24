# CLAUDE.md

This file provides guidance to Claude Code (claude.ai/code) when working with code in this repository.

## What this repository is

LIT is a discrete iteration system `S = (X, F)`, `T = (S, d)`, `A(t+1) = F(A(t))`. The product is now split into two layers:

- **LIT original layer (`src/lit_original.c`, `include/lit_original.h`)**: the ISA-agnostic contribution. One `LitOriginal` is one LIT vCPU: 32 compute clusters sharing one PC and one instruction stream, one group halt/done bit, the V/F graph, the global per-cycle commit, and the weighted Hamming distance. Each `LitCluster` is a 32-slot 64-bit register file. The layer contains **no commodity instruction decoder and no hand-written instruction table**.
- **Commodity host (`vm/qemu-x86/`, external `build/qemu-x86/`)**: QEMU for x86-64 supplies the commodity CPU struct and instruction execution. The intended QOM shape is a `LITX86CPU` subclass of `X86CPU` with 32 cluster register banks and `LitOriginal` attached. The glue must stay small; QEMU is an external source tree, not vendored.
- **Bare-metal / parasitic boot (`vm/baremetal/`)**: two paths. (`a`) A multiboot2 `lit.elf` that GRUB loads directly; milestone 1 enters long mode, prints on serial and VGA text, parses the multiboot2 memory map, and runs the LIT V/F graph on bare metal. It has **no commodity x86 execution backend yet**. (`b`) The installed GRUB `LIT SoC` entry boots the host kernel plus a custom dracut initramfs whose `pre-pivot` hook execs LIT QEMU before pivoting into Fedora; no Fedora userspace runs, and the host kernel supplies hardware/buses. QEMU cannot be a multiboot2 payload (Linux userspace ELF with `INTERP`, glibc, syscalls).

**Naming and nesting.** The product is **LIT SoC**. A LIT SoC is n LIT vCPUs; a LIT vCPU defaults to 32 compute clusters; a compute cluster is a 32-slot 64-bit register file. `cluster_count` and `vcpu_count` are runtime configuration (defaults 32 and 4). Broadcast happens only inside one vCPU, across its clusters. vCPUs have independent PCs and do not broadcast to each other. Silicon target n=128 (4,096 clusters at 32 clusters/vCPU).

**2026-11-24 pivot.** The A64 functional model (former `src/lit.c` + `src/lit_soc.c`) is **deleted from the working tree**. Git history still contains it; do not restore it into the product. The old A64 QEMU accelerator, vendored `qemu/` tree, VM shell, and A64 docs stay deleted. The current direction is x86-64 commodity ISA on the x86 host, with QEMU x86 as the external CPU/SoC framework.

## Build

```sh
./sw/build.sh          # lib/liblit.a and lib/liblit.so from src/lit_original.c
./sw/clean.sh          # remove build/sw and lib/ only
./vm/baremetal/build.sh # build/baremetal/lit.elf (multiboot2)
./vm/baremetal/initramfs/build.sh # /boot/lit-initramfs-$(uname -r).img (parasitic QEMU)
./vm/qemu-x86/build.sh # copy glue + apply lit-x86.patch + build external QEMU
./vm/ubuntu-vnc.sh     # LIT q35 Ubuntu desktop VM (experimental), VNC + viewer
```

Host requirements for the product library: a C11 compiler and `ar`. The QEMU x86 glue is built separately against the external source tree under `build/qemu-x86/` (gitignored); a full QEMU build is not part of `sw/build.sh`. The integration is one patch, `vm/qemu-x86/lit-x86.patch`; `apply.sh` copies the glue into the external tree and applies it idempotently.

## Current status and direction

- The original layer builds with `./sw/build.sh`; the product tree has no test/probe tree, no `dev/`, and no intermediate binaries.
- **Observed QEMU x86 prototype (2026-11-24):** `-cpu lit` ran a 32-bit multiboot guest with 32 cluster `X86CPU` states; after 200 cycles cluster `%eax` values were `0x1043..0x1062`, `d=2`, and a RAM store worked. The debug probes that produced this output were removed afterwards; the evidence is recorded in `memory/status.md`, not shipped as a test.
- **Observed bare-metal milestone 1 (2026-11-24):** a GRUB multiboot2 ISO loaded `build/baremetal/lit.elf`; it entered long mode, printed the memory map and `LIT: cycle=10000 distance=64`, then halted. The host GRUB entry `LIT SoC` now points at the parasitic kernel+initramfs path instead; Fedora remains the default. The initramfs builds and contains QEMU/libs/pc-bios, but the host reboot path is **not boot-tested** yet. There is no commodity x86 backend in the true-bare-metal stub.
- Linux is the user's decision and is being observed manually by the user. Do not claim a Linux, Ubuntu, or desktop boot. `vm/ubuntu-vnc.sh` runs `-M q35 -cpu lit,linux-mode=on` on the LIT QEMU with VNC; it is experimental and does not by itself prove a boot.
- Direction: `LITX86CPU` QOM subtype of `X86CPU`; full `X86CPU` hidden cluster states so helpers/TLBs are valid; one shared LIT PC per vCPU; broadcast one QEMU-translated TB to all clusters; commit the LIT graph each cycle. QOM `cluster-count`/`linux-mode`, the `lit-soc` machine, group port I/O, group MMIO (APIC/IPI and devices), and hidden exception containment are implemented. Still missing: any observed Linux boot.
- **Reference host (measured 2026-11-24):** AMD Ryzen AI 9 HX 370 (Zen 5), 12 cores / 24 threads, 5.158 GHz max, AVX-512 + VPOPCNTDQ/BF16, 2×16 GB DDR5-5600 (~89.6 GB/s theoretical), 1 TB NVMe.
- **Best bare-metal capacity plan for this host:** `cluster_count = 32` per vCPU, `vcpu_count = 12`, 8 GiB UMA, 256 GB disk, LIT virtual clock 2.4 GHz. The 2^8 B/cycle × 2.4 GHz = 614.4 GB/s figure is a silicon/virtual peak; physical DDR5 is ~89.6 GB/s, so memory-heavy guests are DRAM-bound. See `docs/cn/x86-soc.md` section 9.

## Architecture invariants

- **Original first, commodity second.** The LIT original layer owns group control and the graph. QEMU owns the commodity x86-64 instruction semantics. Never hand-write a commodity instruction decoder or a flat opcode table; if a form is missing, extend the QEMU side or fall back to QEMU's execution, not to a private LIT opcode.
- **One group, one PC.** All `cluster_count` clusters of a `LitOriginal` issue every instruction. Control is group-uniform; a mixed predicate or target is divergence. There is no per-cluster PC.
- **The graph lives in the cluster register file.** Native ABI: cluster `i` uses `r[0]=V`, `r[1]=src`, `r[2]=gain`, `r[3]=weight` through `LitClusterOps` (or the inline `cluster[]`); `V_next[i] = oldV[src[i]] * gain[i]`, committed over all 32 slots each cycle, with weighted Hamming into `distance`. In Linux mode the graph moves to the `g_*` shadow arrays so the commodity ABI is untouched. Writes to src/gain reconnect on the next cycle; no mode bit, no graph MMIO page, no host commit call.
- **Broadcast is hard-wired inside a vCPU.** The host loop opens a cycle, issues the same commodity instruction to all 32 cluster register banks, then commits. Native guests and Linux mode both execute every cluster; the vCPU is the supervision granularity. There is no per-cluster time lock. **vCPUs do not broadcast to each other.**
- **C11 original layer, static, no allocator.** `LitOriginal` is a small descriptor (128 bytes) whose cluster array, shadow graph, and cycle scratch are all host-supplied. The layer has no `main`, no host I/O, and no `malloc`. QEMU's executable memory, block cache, and TLB belong to QEMU and the host, not to the original layer.
- **Counts are runtime configuration.** `LitOriginalConfig.cluster_count` sets clusters per vCPU; `LitSoc.vcpu_count` sets LIT vCPUs per SoC. Defaults are 32 and 4; the silicon target is 128 vCPUs. Never hard-code fixed-size arrays or assume a power-of-two count in the layer (slot indexing uses modulo `cluster_count`).
- **The three phases are one foolproof loop.** `lit_original_run()` / `lit_original_step()` perform broadcast -> VF transition -> commit/Hamming in that order. A normal host calls only run/step; `cycle_begin()` / `cycle_commit()` are internal phases used by fine-grained QEMU glue, not a user programming surface.
- **Time and RAM are host-supplied.** The original layer does not read firmware, disks, or device trees. A QEMU x86 SoC supplies RAM, devices, and time. UMA is built from **8 GiB die granules**: product baseline is one die (8 GiB); larger systems stack N dies (N × 8 GiB), and the host places MMIO outside the populated RAM range. Do not silently make one die a variable-size blob.
- **Commodity ISA is x86-64.** The A64 word stream and the A64 flat table are deleted from the working tree. Do not add new A64 instruction semantics to the product.

## QEMU x86 integration notes

- QEMU's `X86CPU` is `struct ArchCPU` with `CPUState parent_obj` followed by `CPUX86State env`. The prototype `LITX86CPU` appends `X86CPU cluster[31]` (full hidden X86CPU layouts) and `LitOriginal`.
- Each hidden cluster has a real `CPUState` and its own TLB (`tlb_init`), so `env_cpu()`, `env_archcpu()`, and softmmu helpers are valid. This is the observed prototype path, not just a QOM registration.
- A generic `CPUClass::lit_exec_tb` hook in `accel/tcg/cpu-exec.c` routes TB execution through `lit_x86_exec_tb`. With `one-insn-per-tb=on` the exact prototype executes one instruction per TB on lane 0 and each hidden cluster, then commits the graph. The experimental Ubuntu VM script turns that option off for throughput, so the graph commits once per TB instead of once per instruction.
- Implemented and observed: QOM `cluster-count` (tested at 8), QOM `linux-mode`, QOM `group-exec` (default on; Linux Ubuntu script sets it off so only the leader executes scalar OS code while native LIT guests keep full-cluster broadcast), the `lit-soc` machine (default 4 vCPUs/8 GiB), group port I/O, group MMIO (APIC/IPI and IOAPIC/device transactions happen once, on cluster 0), hidden interrupt masking, and hidden exception containment. `lit` is a CPU model, not machine-locked: `-M q35 -cpu lit` works (observed with `cluster-count=8` and `-smp 2`); `lit-soc` only supplies defaults. Firmware and guest are split by PC: `<1 MiB`, OVMF DXE (`0x00800000..0x00c00000`), OVMF PEI low RAM (`0x70000000..0x80000000`), and 32-bit pflash (`0xFFC00000..0x100000000`) run on cluster 0 only; other guest code (including high-canonical Linux kernel text) is broadcast.
- Still incomplete: any Linux boot. Linux is the user's decision.
- Keep the glue minimal and out-of-tree: `vm/qemu-x86/` holds the C files, one `lit-x86.patch`, idempotent `apply.sh`, and `build.sh`; `build/qemu-x86/` is the external checkout. Do not copy QEMU source into the repository.

## Product boundaries

- Keep the LIT original layer **C-only**; no RTL/HDL, Verilog/SystemVerilog, test benches, vendor board models, or a build system beyond `sw/`.
- **Do not re-vendor QEMU.** No `qemu/` source tree, no copy of upstream QEMU in git. Use the external `build/qemu-x86/` checkout and a small glue/patch set under `vm/qemu-x86/`.
- The old A64 QEMU accelerator, `vm/lit-vm.sh`, `vm/qemu-accel/`, and the A64 docs stay deleted. The current QEMU use is x86-64 only.
- Do not add a test/probe/demo tree back to the product. Verification is external and its results live in `memory/status.md`; the product ships only source and build scripts.
- Do not claim any boot stage that has not been observed with the current tree. The observed multiboot closed loop is not Linux; Linux is the user's decision.
- `memory/` and `docs/` are documentation. `docs/cn/x86-soc.md` and `docs/en/x86-soc.md` define the current LIT SoC nested architecture; keep them, `README.md`, and this file in sync. Do not present old A64 material as current.

## Key files

| Path | Role |
|---|---|
| `include/lit_original.h`, `src/lit_original.c` | ISA-agnostic LIT original layer: default 32 clusters/vCPU (configurable), shared PC/group halt, V/F graph, per-cycle commit, Hamming |
| `sw/build.sh`, `sw/clean.sh` | C11 library build and clean |
| `vm/baremetal/` | multiboot2 `lit.elf` stub, dracut initramfs that execs LIT QEMU, GRUB entry + installer |
| `vm/qemu-x86/` | QEMU x86 glue, one `lit-x86.patch`, idempotent `apply.sh`, and `build.sh` |
| `vm/ubuntu-vnc.sh` | LIT q35 Ubuntu desktop VM (experimental), `-cpu lit,linux-mode=on,group-exec=off`, SeaBIOS + direct `-kernel/-initrd`, VNC :1 + local viewer |
| `build/qemu-x86/`, `build/qemu-x86-build/` | external QEMU v10.2.4 source and build (gitignored) |
| `memory/` | causal memory: `MEMORY.md`, `design.md`, `status.md`, `hardware.md`, `history.md` |
| `docs/cn/x86-soc.md`, `docs/en/x86-soc.md` | LIT SoC nested architecture, three claims, QEMU x86 registration |
