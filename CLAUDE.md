# CLAUDE.md

This file provides guidance to Claude Code (claude.ai/code) when working with code in this repository.

## What this repository is

LIT is a discrete iteration system `S = (X, F)`, `T = (S, d)`, `A(t+1) = F(A(t))` implemented as a static C11 library with two layers:

- the **CPU** (`src/lit.c`): 128 AArch64-style cores, each with its own registers, SP, PC, NZCV, halt bit, and EL1 exception state, running one shared program over a von Neumann memory bus;
- the **SoC** (`src/lit_soc.c`): RAM, an MMIO bus, a UART, a cycle timer, hart start/stop registers, a poweroff port, and a read-only identity block, wrapping the CPU as a bare-metal machine.

The "machine" is the 128 cores; their register files also hold the LIT graph. The library has no `main`, performs no host I/O, and uses no allocator. `tools/` holds runnable host-side checks.

The LIT implementation is intentionally **C-only**. RTL/HDL, Verilog/SystemVerilog, test benches, the Makefile, and FPGA/chip tooling were deliberately removed; do not reintroduce them. The vendored `qemu/` directory is upstream QEMU 10.0.2 plus the LIT CPU target; treat the rest of that tree as third-party code and keep changes there limited to the LIT integration.

## Build and run

```sh
./sw/build.sh     # cc -std=c11 -Wall -Wextra -Werror -O2 on all units
./sw/clean.sh     # removes lib/, build/sw/, build/guest/, generated objects, .DS_Store
./tools/bench.sh  # builds and runs the hyperfine benchmark (requires hyperfine)
```

`build.sh` writes `lib/liblit.a` and `.dylib`/`.so` containing `lit.o`, `lit_soc.o`, and `lit_ooo.o`.

Link the library with no math library:

```sh
cc -std=c11 -Iinclude my.c lib/liblit.a
```

`tools/bench.sh` runs three modes: `broadcast` (shared program advancing every core), `hamming` (weighted Hamming over 128 slots), and `both`.

There is **no test suite, no test runner, and no make**. Validate changes with the standalone programs:

```sh
cc -std=c11 -Wall -Wextra -Werror -O2 -Iinclude tools/vm_check.c lib/liblit.a -o /tmp/vm_check && /tmp/vm_check
cc -std=c11 -Wall -Wextra -Werror -O2 -Iinclude tools/boot_demo.c lib/liblit.a -o /tmp/boot_demo && /tmp/boot_demo
./guest/build.sh
cc -std=c11 -Wall -Wextra -Werror -O2 -Iinclude tools/elf_demo.c lib/liblit.a -o /tmp/elf_demo && /tmp/elf_demo
cc -std=c11 -Wall -Wextra -Werror -O2 -Iinclude tools/broadcast_demo.c lib/liblit.a -o /tmp/broadcast_demo && /tmp/broadcast_demo
cc -std=c11 -Wall -Wextra -Werror -O2 -Iinclude tools/ooo_check.c lib/liblit.a -o /tmp/ooo_check && /tmp/ooo_check
cc -std=c11 -Wall -Wextra -Werror -O2 -Iinclude tools/pillars_check.c lib/liblit.a -o /tmp/pillars_check && /tmp/pillars_check
```

`guest/build.sh` needs an `aarch64-elf` GCC toolchain (Homebrew: `aarch64-elf-gcc`). It cross-compiles the guest C with `x0..x3` fixed, disassembles every compiled guest object except `graph.S` to prove those registers are unused, links, and emits `build/guest/hello.elf` and `build/guest/broadcast.elf` plus `.bin`.

`vm_check` runs the core and SoC checks (currently 1243 checks, 0 failures, `sizeof(M) = 55,744`). `boot_demo` loads a hand-encoded A64 image into RAM, boots hart 0, starts hart 1 through MMIO, synchronizes on a RAM flag, prints through the UART, and powers off with exit code `0x600D`. `elf_demo` loads `build/guest/hello.elf` with `lit_soc_load_elf`, runs the compiled C guest, and checks its console, exit code, and graph state. `broadcast_demo` loads `build/guest/broadcast.elf`, which starts all 128 harts at one entry; every hart derives its slot from `MPIDR_EL1` and rewrites its own edge, and the host checks the transcript, exit code, and the resulting ring permutation in `x1..x3`. `pillars_check` runs one machine sequence that exercises the three architectural claims every cycle — broadcast, the dynamic graph move, weighted Hamming — plus the secondary out-of-order issue/commit window, and checks 557 assertions with 0 failures. The QEMU acceptance is `qemu/build/qemu-system-lit -M lit-soc -kernel build/guest/hello.elf -display none -serial stdio` and the same with `-smp 128` and `broadcast.elf`; both must print their four-line transcript and exit 13.

Useful invariants:

- a one-hot ring `m_graph_set_edge(&m, i, 0, (i+1)%LIT_N, 1)` with `V[0] = 1` moves the 1 to slot 127 in one `m_step()` and reports distance 2, `done = 1`;
- `sizeof(M) = 55,744`; `sizeof(LitSoc) = 1,170,664` (about 1.1 MiB). Both must live in static/global storage.

## Architecture

The public surface is `include/lit.h`, `include/lit_soc.h`, `include/lit_ooo.h`, and `include/lit_mmio.h`; the implementation is `src/lit.c`, `src/lit_soc.c`, and `src/lit_ooo.c`. Read them before changing semantics.

### Machine state (`M`)

`M` contains `x[128][32]` uint64 registers, `sp[128]`, `pc[128]`, `nzcv[128]`, `halted[128]`, one shared `prog[4096]` instruction window (16 KiB), `prog_len`, `done`, `distance`; the attached memory pointer/size and bus callbacks; the 16 KiB fetch-window base/valid flag; and per-core `vbar/elr/esr/far/spsr/daif`. It is 55,744 bytes and must stay in static/global storage, never on the stack.

- 128 cores run the same program, each with its own registers, SP, flags, and PC; cores may diverge.
- There is no register-file-only limitation any more: data lives in attached RAM. Without RAM the CPU keeps the legacy program-only mode.
- Register 31 is SP in add/subtract-immediate forms and XZR (reads 0, writes discarded) elsewhere; `sp[c]` is a separate field.
- No FP/SIMD, privilege changes beyond the EL1 model, or interrupts. `MPIDR_EL1` returns `0x40000000 | core_number`.

### Von Neumann memory

This is **not** a Harvard machine. With RAM attached (`m_attach_memory`), the PC is a real address into that RAM. Instructions are fetched from RAM; `prog[]` is a 16 KiB instruction window/cache:

- `fetch_word` refills the window from RAM whenever the PC leaves `[icache_base, icache_base + 16 KiB)`, with `icache_base = pc & ~0x3FFF`;
- a store into the window invalidates it (`m_mem_write` and the SoC loader both clear `icache_valid`), so self-modifying code is coherent with normal one-cycle visibility;
- a store into RAM and a fetch both go through the same address space. Do not describe this as Harvard and do not split code and data into separate windows.

Without RAM, PC is an offset into `prog[]` (legacy mode). `m_load_program` writes attached RAM as well as the window when RAM is present.

### Load/store and exceptions

Implemented memory words: unsigned scaled imm12 `LDR/STR`, unscaled/pre/post imm9 `LDUR/STUR`, register-offset forms with LSL/UXTW/SXTW/SXTX index options (the S bit scales by the access size), `LDR/STR` literal, `LDP/STP` (including `LDPSW`), signed byte/half/word loads (`LDRSB/LDRSH/LDRSW`), 8/16/32/64-bit access, SP as base when Rn=31, byte-accurate unaligned RAM. `PRFM` is a no-op because there are no data caches; LSE atomics are not implemented. Reserved/unallocated encodings halt.

EL1 synchronous exceptions use the vector at `VBAR_EL1 + 0x200`. Each core stores `VBAR_EL1`, `ESR_EL1`, `ELR_EL1`, `FAR_EL1`, `SPSR_EL1`, `DAIF`. EC values: `0x15` SVC, `0x25` data abort, `0x21` instruction abort, `0x00` undefined, `0x3C` BRK. DFSC `0x05` is a translation fault (unmapped MMIO, out-of-RAM access, or a bus reject); `0x21` is a PC alignment fault; data-abort ISS bit `0x40` means write. `ERET` restores PC, NZCV, DAIF, and PSTATE. If `VBAR_EL1` is 0 or misaligned, the core halts and does **not** record ESR/ELR/FAR — this preserves the legacy contract.

### Graph in the register file

The graph is not a second state array. Each core's `x0..x3` are the graph:

```text
x0 V     x1 src     x2 gain     x3 weight
```

`x4..x30` remain ordinary A64 scratch. Slot sources are masked to the low 7 bits. Each slot has exactly one in-edge: `m_step()` snapshots V and `x3`, computes every `V_next[i] = oldV[src[i]] * gain[i]`, executes one A64 instruction per live core, then commits `V_next` to `x0` and accumulates weighted Hamming into `m->distance`. There is no summation, combine rule, XOR, or product mode.

**Reconnection is automatic and must stay automatic.** Writing `x1`/`x2` in ordinary A64 code changes the graph rule for the next cycle; there is no enable bit, mode switch, MMIO graph page, or host "commit" call. `x0..x3` stay reserved for the graph even in the SoC ABI.

- The graph owns `x0`: an A64 write to `x0` is visible to that instruction but overwritten by the commit.
- A64 writes to `x1`/`x2` reconnect the graph on the **next** cycle.
- The halting cycle still commits one graph transition; `done` rises only when every core is halted; `m_step()` returns immediately once `done`.
- The snapshot buffers are static: `m_step()` is not reentrant and two `M` instances cannot be stepped concurrently.
- A VMM can split one cycle with `m_cycle_begin`, `m_cycle_step` (one hart, any order), and `m_cycle_commit`; the result must equal `m_step` exactly. Only one cycle may be open process-wide, and a host on several threads must serialize the calls because the graph snapshot and 16 KiB fetch window are shared.
- Per-hart lifecycle is `m_core_reset` (clears that hart's registers, including graph `x0..x3`), `m_core_start` (wake at an entry, keep registers), `m_core_stop`, `m_core_running`, and `m_running_count`.
- `lit_soc_boot` installs the identity map (`src=i`, `gain=1`, `weight=1`) and seeds `V[0] = 1`, so the canonical one-hot state survives.

### Out-of-order control layer

`include/lit_ooo.h` and `src/lit_ooo.c` implement issue control as a finite-state machine: `LitOpState { READY, ISSUE, EXEC, COMMIT }`, predecessor count `p_i`, deterministic lowest-index issue, in-order commit, and external holds for predecessors outside the window. It is wired into every machine cycle, not a graph mode: `m_cycle_begin` opens a 128-slot window, `m_cycle_step` admits each hart's single instruction in arrival order, and `m_cycle_commit` retires `0..LIT_N-1` before installing `V_next`. Because the broadcast and V snapshot make every slot's operands available at the cycle boundary, all slot ops have `p_i = 0`; execution order may follow hart arrival, but commit order is fixed and architectural results are unchanged. Out-of-order is the secondary modern-CPU adaptation, not a fourth architectural claim. Do not add a mode bit or route it through MMIO. `tools/ooo_check.c` and `tools/pillars_check.c` are the gates. A future multi-instruction window may widen this layer; do not silently change the one-instruction-per-hart contract without updating the ISA/VM docs and checks.

### A64 implementation

`lit_a64_*` functions are pure encoders that build real ARMv8-A words. `exec_insn()` decodes by mask, not by a private format. Keep encodings official and unsupported/reserved words halting — never give a word a private meaning.

- Invalid PC or branch target (misaligned or outside the RAM/window) halts the core; with RAM attached, the target must stay below `mem_size`.
- `BL`/`BLR` writes x30 before validating the target; on a bad target the link write stands and only PC freezes.
- W-form writes clear the upper 32 bits. Division by zero returns 0.
- `m_load_program` preserves register contents, resets PC/halt/done; call `m_clear` first for a cold start. `m_reset` resets only PC/halt/done. `m_broadcast` installs a one-word program. `m_graph_init` writes only `x0..x3`, leaving scratch registers alone.

### SoC wrapper (`LitSoc`)

`include/lit_soc.h` defines the machine: 1 MiB flat RAM at 0, MMIO at `0x4000_0000`:

| Base | Device |
|---|---|
| `0x0000_0000` | RAM (1 MiB, little-endian) |
| `0x4000_0000` | UART: RBR/THR `+0x00`, LSR `+0x04`, CR `+0x08` |
| `0x4000_1000` | timer: 64-bit time `+0x00`, HZ `+0x08`, ticks/step `+0x0C` |
| `0x4000_2000` | hart start/stop, 128 words, one per hart |
| `0x4000_3000` | poweroff; the written value is the exit code |
| `0x4000_4000` | syscon: magic `LIT1`, harts, RAM size, version, image limit, HZ |

Boot policy: `lit_soc_boot(soc, entry)` cold-boots the CPU, leaves hart 0 running at `entry`, parks harts 1..127, sets `sp[h] = 1 MiB - h*2048`, installs the identity one-hot graph, and resets devices. Images must end at or below `LIT_SOC_IMAGE_LIMIT` (0xC0000); the top 256 KiB is stack space.

The host loads bytes/words (`lit_soc_load`, `lit_soc_load_words`), runs (`lit_soc_run`) or drives the same cycle hart by hart (`lit_soc_cycle_begin`, `lit_soc_cycle_step`, `lit_soc_cycle_commit`; the timer advances once per commit), drains or injects console bytes through the UART rings, and controls harts through the host API. Poweroff stops every hart and makes `lit_soc_run` return `LIT_SOC_RUN_EXITED`. A guest can start or stop harts through the MMIO registers; a hart cannot usefully start itself mid-instruction (its PC write would be overwritten by the cycle's commit).

`include/lit_mmio.h` holds the board contract shared by host and guest (RAM/stack/image-limit constants, MMIO bases and offsets, timer HZ, hart entry macro, syscon fields).

### QEMU integration

QEMU has no out-of-tree CPU execution backend. The product path is to register LIT as a real QEMU CPU target and machine (`lit-softmmu`, `lit-cpu`, `lit-soc`) through a QEMU source patch/branch, not as a PCI/MMIO lane device or plugin. A device host is explicitly rejected: this is a 128-vCPU CPU/SoC, not a smart peripheral. The QEMU 10.0.2 source tree is vendored under `qemu/` in this repository; `qemu/hw/lit/model/` symlinks back to `src/` and `include/`, and QEMU build output stays untracked. Q1 registers one QEMU vCPU whose translator emits one helper call per instruction; the helper runs a full 128-hart `lit_soc_cycle_*` cycle, the QEMU PC follows hart 0, the board's RAM is mapped with `memory_region_init_ram_ptr` so TBs can be allocated, and a 1 ms realtime timer drains the UART ring to a chardev and requests shutdown when the board finishes. `QEMU_ARCH_LIT` is bit 24. Q2 (128 QEMU vCPUs, multi-threaded TCG, a 128-way barrier, and a machine lock serializing the shared fetch window) is running; Q3 is device/observability work. The full staged plan, QOM layout, and limits are in `docs/en/qemu.md` and `docs/cn/qemu.md`. Keep the native `lit_soc_*` runner as the reference for transcripts, exit codes, and exact ticks.

### ELF images and guest C

`lit_soc_load_elf(soc, image, size, &entry)` accepts ELF64 little-endian AArch64 `ET_EXEC`. It validates the header and program-header table, then validates **every** `PT_LOAD` before writing RAM, so a rejected image leaves memory untouched. Each segment must fit below `LIT_SOC_IMAGE_LIMIT`; `p_memsz` bytes are zeroed and `p_filesz` copied (so `.bss` needs no file space). Non-`PT_LOAD` headers are ignored. It clears `icache_valid`, returns `e_entry` and does not boot; call `lit_soc_boot` afterwards.

`guest/` is the freestanding guest SDK and is deliberately **not** a C library:

- `guest/include/lit_guest.h` — MMIO, UART console, timer, hart start/stop, poweroff, `hlt`/`nop`, and graph access prototypes;
- `guest/crt0.S` — `_start`: fallback stack check, `bl main`, poweroff 0 if `main` returns;
- `guest/graph.S` — the only guest code allowed to name `x0..x3`;
- `guest/linker.ld` — flat image at 0x10000 below the stack area;
- `guest/hello.c`, `guest/broadcast.c`, and `guest/build.sh` — demo guests and build/gate. `broadcast.c` uses all 128 harts and no broadcast instruction; the shared program is the broadcast.

The guest C ABI is **not AAPCS**. AAPCS assigns arguments to `x0..x7` and returns in `x0`, which collide with the graph. Therefore out-of-line guest functions are `void f(void)`, data goes through globals, and argument-taking helpers are `static inline __attribute__((always_inline))`. `guest/build.sh` passes `-ffixed-x0..x3` and fails if any compiled guest object (except `graph.S`) mentions those registers.

## Conventions

- Keep the model minimal: `S=(X,F)`, `T=(S,d)`, iteration, weighted Hamming. Do not add deep learning, backpropagation, attention, SAT solvers, or large dependencies.
- Pure C11, static/global state, no `malloc`/`calloc`/`free`, no build system.
- Guest C keeps the restricted `void(void)` ABI; only `guest/graph.S` may name `x0..x3`. The build gate must keep rejecting compiled code that steals a graph register.
- The ELF loader validates every `PT_LOAD` before touching RAM and never loads above `LIT_SOC_IMAGE_LIMIT`.
- Comments are MIT-undergraduate-style English.
- `docs/en/` and `docs/cn/` mirror each other (`architecture.md`, `lit.md`, `isa.md`, `vm.md`, `qemu.md`); keep both in sync when changing documented behavior. `README.md` is English.
- When `sizeof(M)` or the SoC layout changes, update the documented numbers and the smoke-check invariant in the same change.
