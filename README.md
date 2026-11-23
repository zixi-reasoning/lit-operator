# LIT

One discrete machine: 128 AArch64 cores with the LIT dynamic graph in
their register files, plus a bare-metal SoC wrapper. Implemented as a static
C11 library.

The state-machine layer stays small:

```text
S = (X, F),   T = (S, d),   A(t+1) = F(A(t))
```

`V[i]` is the 64-bit potential at slot `i`, a natural number. Each slot names
one source `src[i]` and one gain `gain[i]`. One transition multiplies the old
potential by the mapping and assigns the result straight to the out-edge:

```text
V_next[i] = oldV[src[i]] * gain[i]
```

There is no summation, combine rule, XOR, or product mode.

All reads come from the old V snapshot, so cross-slot reads do not depend on
update order. `d` is weighted Hamming distance on the bit patterns.

## Why this shape

An algorithm has three classical elements: finiteness, discreteness, and
sequential execution (sequential iteration). LIT takes them as the machine
contract and names both halves of `S` with a finite symbol description length:

```text
S = (X, F),   X = V_{L=32},   F = f_{L=32},   T = (S, d)
```

`L` is the naming length. 32 is the recommended value, not a fixed constant;
this build realizes it in 32-bit instruction words and 32 registers per hart.
One cycle is one application of `F`, and the parallel harts are coordinates
inside that one iteration, not separate programs. The convergence guarantee is
external: the machine supplies a finite discrete space and an exact weighted
Hamming measurement, so a certified `F` reaches a fixed point or a cycle after
finitely many cycles. The full rationale is in `docs/en/architecture.md`.

## One machine, not two layers

The graph is not a second design and not a second state array. It is mapped
into the register file of the 128-core A64 machine:

```text
x0   V[i]                potential
x1   src[i]              source slot
x2   gain[i]             mapping gain F[i]
x3   weight[i]           Hamming weight
```

`x4..x30` are ordinary A64 scratch registers. One `m_step()` is one unified
machine cycle:

1. snapshot the old `x0` and `x3`;
2. compute every `V_next` from the old V and the current `x1`/`x2`;
3. issue one official A64 instruction on every live core;
4. install `V_next` into `x0` of every slot and measure `d(old V, new V)`
   in `m->distance`. The A64 writes of step 3 already landed; commit does
   not replay them.

A64 software writes `x1`/`x2` to reconnect the graph from computed results;
the new connection is read by the next cycle. This is automatic: there is no
mode switch, enable bit, or graph device to program. An A64 write to `x0` is
visible to that cycle's instruction but the graph commit overwrites it. The
halting cycle still commits one graph transition. `done` rises when every
core is halted.

### Three claims in the clock loop

The machine's selling point is three steps that happen unconditionally in
every cycle, and that a guest cannot address at all:

1. **Broadcast.** One instruction is issued on every live hart from the
   shared program store. There is no broadcast opcode; the hardware issue
   port is the broadcast.
2. **Dynamic graph move.** The snapshot computes
   `V_next[i] = oldV[src[i]] * gain[i]`, moving potential along the graph.
   Writing `x1`/`x2` with ordinary A64 code changes the move for the next
   cycle.
3. **Weighted Hamming.** At commit the machine measures
   `d = sum(weight[i] * popcount(oldV[i] ^ newV[i]))`. This is the lock on
   the state: `d = 0` is a fixed point.

No guest instruction, MMIO register, or mode bit enables, disables, or
addresses any of the three. They are CPU behavior, like a clock, not an API.

Out-of-order issue is a secondary consequence for modern parallel CPUs, not
a fourth architectural claim. Every cycle also opens a 128-slot issue window
with all `p_i = 0`; harts may execute in arrival order, but commit retires
`0..127` before `V_next` is installed. It changes neither `V` nor `d`.

## Von Neumann memory

The machine is not Harvard. With RAM attached (`m_attach_memory`), a PC is a
real address into that RAM and instructions are fetched from it. The shared
`prog[4096]` array is a 16 KiB instruction window: whenever the PC leaves the
current 16 KiB-aligned window, the CPU refills it from RAM. A store into the
window invalidates it, so self-modifying code is coherent.

Data and code share the same address space. Unaligned RAM access is
byte-accurate. Addresses outside RAM go to the MMIO bus; a rejected bus
access becomes an EL1 data abort. Without RAM attached, the CPU keeps the
legacy program-only mode where the PC indexes `prog[]`.

## Bare-metal SoC

`include/lit_soc.h` wraps the CPU as a board:

| Range | Device |
|---|---|
| `0x0000_0000`–`0x000F_FFFF` | 1 MiB flat RAM (image and data) |
| `0x4000_0000` | UART: RBR/THR, LSR, CR |
| `0x4000_1000` | 64-bit cycle timer, HZ, ticks per cycle |
| `0x4000_2000` | 128 hart start/stop registers |
| `0x4000_3000` | poweroff port; written value is the exit code |
| `0x4000_4000` | syscon: magic `LIT1`, harts, RAM, version, limit, HZ |

`lit_soc_boot` cold-boots the CPU, leaves hart 0 running at the entry, parks
harts 1..127, gives hart `h` a stack top at `1 MiB - h*2048`, and installs the
identity graph seeded one-hot. The top 256 KiB of RAM is stack space, so
images end at or below `0xC0000`.

The host loads raw words or an ELF64 image (`lit_soc_load_elf`), runs the
machine, and drains the UART transmit ring itself; the library never performs
I/O. A guest starts another hart by writing its entry to the hart register,
reads the timer as an ordinary MMIO word, and powers off by writing the exit
port.

The ABI reserves `x0..x3` for the graph; `x4..x30`, SP, and the stack are
ordinary. The graph advances on every cycle because it is part of the CPU,
not because software asked it to.

Below the board, the CPU API exposes what a VMM needs: `m_core_reset`,
`m_core_start`, `m_core_stop`, and `m_core_running` for one hart's lifecycle;
`m_cycle_begin`, `m_cycle_step`, and `m_cycle_commit` to run the same global
graph transition with harts stepped in any order. The graph snapshot and the shared
fetch window are static, so a host must serialize those calls. Registering
this machine in QEMU therefore means adding a CPU target and machine, not a
PCI device. The vendored QEMU 10.0.2 tree under `qemu/` does exactly that
(Q2: 128 QEMU vCPUs and a lockstep barrier, booting
`build/guest/hello.elf` and `build/guest/broadcast.elf`, UART to a chardev,
poweroff to a clean shutdown); the C model remains authoritative. The staged
plan and the built file list are in `docs/en/qemu.md`.

## Layout

```text
include/lit.h        the CPU type, encoders, graph register map, bus
include/lit_ooo.h    the four-state out-of-order issue controller
include/lit_mmio.h   the board contract shared by host and guest
include/lit_soc.h    the SoC memory map, devices, and host API
src/lit.c            the 128-core CPU in C
src/lit_soc.c        the SoC wrapper and ELF64 image loader in C
src/lit_ooo.c        predecessor-count execution control in C
guest/                    freestanding C guest SDK, crt0, linker script
sw/                       no-make C build scripts
tools/                    bench.sh, vm_check.c, boot_demo.c, elf_demo.c,
                          broadcast_demo.c, ooo_check.c, pillars_check.c
docs/cn|en/               machine notes, ISA, VM/SoC, and QEMU CPU port
qemu/                     vendored QEMU 10.0.2 plus the LIT CPU target
memory/                   exported development notes (documentation only)
```

## Build

```sh
./sw/build.sh
```

Outputs:

```text
lib/liblit.a
lib/liblit.dylib        # Linux: liblit.so
```

Both translation units are included. Link it; no math library is needed:

```sh
cc -std=c11 -Iinclude my.c lib/liblit.a
```

Remove generated binaries, objects, and libraries while keeping the build
scripts:

```sh
./sw/clean.sh
```

## Graph in the register file

```c
#include "lit.h"

/* x0..x3 are the graph map; x4..x30 stay ordinary A64 scratch. */

void m_graph_init(M *m);                       /* identity src, gain 0,
                                                  weight 1 */
int  m_graph_set_edge(M *m, int i,             /* one in-edge per slot */
                          uint32_t src, uint64_t gain);

uint64_t m_graph_distance(const M *m);         /* last m_step() result */
```

`m_graph_set_edge()` writes the same words the A64 program sees: `x1` is the
source and `x2` is the gain. There is exactly one in-edge per slot.

A ring of slots uses cross-slot reads directly:

```c
static M m;

m_clear(&m);
m_graph_init(&m);
for (int i = 0; i < LIT_N; ++i)
    m_graph_set_edge(&m, i, (i + 1) % LIT_N, 1);
m.x[0][LIT_GRAPH_V] = 1;                 /* one-hot V at slot 0 */

m_load_program(&m, (const uint32_t[]){ lit_a64_hlt(0) }, 1);
m_step(&m);

/* V moved from slot 0 to slot 127; the weighted Hamming distance is 2. */
```

## Machine state

```c
#include "lit.h"

typedef struct {
    uint64_t x[LIT_N][LIT_REGS];  /* 128 x 32 registers; x0..x3 graph */
    uint64_t sp[LIT_N];
    uint32_t pc[LIT_N];
    uint8_t  nzcv[LIT_N];
    uint8_t  halted[LIT_N];
    uint32_t prog[LIT_PROG_MAX]; /* 16 KiB instruction window */
    int      prog_len;
    int      done;
    uint64_t distance;          /* last graph transition */

    /* attached memory and bus */
    uint8_t *mem;  uint64_t mem_size;
    lit_bus_read_fn bus_read;  lit_bus_write_fn bus_write;  void *bus_ctx;
    uint32_t icache_base;  uint8_t icache_valid;

    /* per-core EL1 exception state */
    uint64_t vbar[LIT_N], elr[LIT_N], esr[LIT_N], far[LIT_N];
    uint32_t spsr[LIT_N];  uint8_t daif[LIT_N];
} M;
```

`LIT_N` is 128, `LIT_REGS` is 32, and `LIT_PROG_MAX` is 4096 words. `M` is
55,744 bytes and lives in static storage. Register 31 reads as XZR; the
add/subtract-immediate forms use it as SP, which lives in `sp[c]`.

```c
static M m;

uint32_t program[] = {
    lit_a64_mrs_coreid(4),           /* x4 = 0x40000000 | core number */
    lit_a64_add_imm(1, 5, 4, 3, 0),  /* x5 = x4 + 3 */
    lit_a64_hlt(0)
};

m_clear(&m);
m_load_program(&m, program, 3);
m_run(&m, 16);

printf("core 0 x5 = %llu\n",
       (unsigned long long)m_get_reg(&m, 0, 5));
```

`m_load_program` writes attached RAM too, resets PC and halt state, and keeps
registers, so use `m_clear` first for a cold start. `m_run` stops when all
cores halt or when its step limit is reached.

## Bare-metal example

```c
#include "lit_soc.h"

static LitSoc soc;                       /* about 1.1 MiB: static storage */

uint32_t image[] = {
    lit_a64_movz(1, 4, 0x4000, 1),       /* x4 = 0x40000000 (UART) */
    lit_a64_movz(0, 5, 'A', 0),
    lit_a64_str_imm(0, 5, 4, 0),         /* STRB w5, [x4] */
    lit_a64_add_imm(1, 4, 4, 3, 1),      /* x4 += 0x3000 -> poweroff */
    lit_a64_movz(0, 5, 0, 0),
    lit_a64_str_imm(2, 5, 4, 0),         /* exit code 0 */
    lit_a64_hlt(0)
};

lit_soc_init(&soc);
lit_soc_load_words(&soc, 0, image, 7);
lit_soc_boot(&soc, 0);

lit_soc_run(&soc, 1000);                 /* LIT_SOC_RUN_EXITED */
char c = 0;
lit_soc_console_read(&soc, &c, 1);       /* c == 'A' */
```

`tools/boot_demo.c` is the full version: hart 0 prints a banner, starts hart
1 through the hart register, waits on a shared-memory flag, prints a final
line, and powers off with exit code `0x600D`.

## Compiled guest images

`lit_soc_load_elf` loads an ELF64 little-endian AArch64 `ET_EXEC` image. Every
`PT_LOAD` segment must fit below `LIT_SOC_IMAGE_LIMIT`; `p_memsz` bytes are
zeroed and `p_filesz` bytes copied, so `.bss` is cleared. All segments are
validated before RAM is touched, and the loader returns the entry address
without booting the machine.

`guest/` is a small freestanding C SDK for that format:

```text
guest/include/lit_guest.h   UART, timer, harts, poweroff, graph helpers
guest/crt0.S               _start: fallback stack check, call main
guest/graph.S              the only code that names x0..x3
guest/linker.ld            flat image at 0x10000, below 0xC0000
guest/hello.c              demo guest
guest/build.sh             cross-compile, register gate, link
```

The build needs an `aarch64-elf` GCC toolchain:

```sh
./guest/build.sh             # hello.elf/.bin and broadcast.elf/.bin
```

The guest C ABI is **not** AAPCS. Because `x0..x3` are the graph, out-of-line
functions are `void f(void)` and exchange data through globals; argument-taking
helpers are `static inline`. The build passes `-ffixed-x0..x3` and then
disassembles every compiled guest object except `graph.S` to prove those
registers are never used. `tools/elf_demo.c` loads the result and checks it:

```text
elf guest: boot
hart 1: online
graph: v 1 -> 0
elf: ok
elf_demo: entry=0x10000 exit=24589 ticks=297 ok
```

The demo starts hart 1, then reconnects slot 0 to read slot 1 from ordinary
compiled C. The reconnection is automatic: no mode bit and no graph device.

`build/guest/broadcast.elf` takes the other direction: hart 0 starts all 127
secondaries at one shared entry, every hart derives its slot from `MPIDR_EL1`,
and every hart rewrites its own edge. No guest instruction is a broadcast — one
shared program issuing one instruction per live hart per cycle *is* the
broadcast. `tools/broadcast_demo.c` checks the transcript and the ring the
guests built:

```text
broadcast: hart 0
broadcast: 128 harts online
broadcast: ring live
broadcast: ok
broadcast_demo: entry=0x10000 exit=24589 ticks=1642 ok
```

## Official A64 subset

Every executed word is an official ARMv8-A A64 encoding. There is no private
instruction format and no private meaning for an unsupported word: such a
word halts the core.

Implemented:

- `NOP`, `HLT #imm16`, hints and barriers as no-ops
- `MRS`/`MSR` for `MPIDR_EL1`, `CurrentEL`, `DAIF`, `VBAR_EL1`, `ESR_EL1`,
  `ELR_EL1`, `SPSR_EL1`, `FAR_EL1`
- `MOVN` / `MOVZ` / `MOVK`, `MOV`/`MVN`
- `ADD`/`SUB` immediate and shifted register, with and without flags,
  including SP
- `AND`/`ORR`/`EOR`/`ANDS`, `BIC`/`ORN`/`EON`/`BICS`, logical immediates
- `LSL`/`LSR`/`ASR` immediate and register forms, raw `UBFM`/`SBFM`
- `MADD`/`MSUB`/`MUL`, `UDIV`/`SDIV`, `CMP`/`CMN`
- `CSEL`/`CSINC`/`CSINV`/`CSNEG`
- `ADR`/`ADRP`
- `LDR`/`STR` (unsigned offset, unscaled, pre/post, register offset with
  LSL/UXTW/SXTW/SXTX index options), `LDP`/`STP`, `LDPSW`, `LDR` literal,
  signed byte/half/word loads, 8/16/32/64-bit widths
- `B`/`BL`, `B.cond` (all 16 encodings; NV is never taken), `CBZ`/`CBNZ`,
  `BR`/`BLR`/`RET`
- `SVC #imm16`, `BRK #imm16`, `ERET`

Not implemented: FP/SIMD, atomics/LSE, interrupts, MMU, and privilege
levels beyond the EL1 model. `PRFM` is accepted as a no-op because there
are no data caches. There is one address space shared by fetch and data.

The encoders build official A64 words. For example:

```text
mrs x3, mpidr_el1   = 0xD53800A3
hlt #1              = 0xD4400020
ret                 = 0xD65F03C0
```

## Checks and benchmarks

`tools/vm_check.c` runs 1243 architectural checks over the CPU and SoC: the
legacy ring, the 16 KiB fetch window, self-modifying code, the load/store
matrix, SP writeback, MMIO, 128-core divergence, per-hart reset and stop,
out-of-order split cycles, the SoC split-cycle tick rule, SVC/ERET, data
and instruction aborts, the UART/timer/hart/poweroff devices, boot policy,
the graph seed, and the ELF64 loader (two `PT_LOAD` segments, `.bss`
clearing, and malformed-image rejection). `tools/ooo_check.c` checks the
four-state issue controller: predecessor counts, out-of-order issue with
in-order commit, external holds, cycle detection, the 128-op limit, and
repeatability.

`tools/pillars_check.c` is the single acceptance gate for the clock loop. It
runs one machine sequence that exercises broadcast (all 128 harts execute the
shared instruction), the dynamic graph move (an `x1` write reconnects the
next cycle), weighted Hamming (the `x3` weights produce distance 6), and the
secondary out-of-order window (issue 127..0, commit 0..127) on the same
machine: `557 checks, 0 failures`.

```sh
cc -std=c11 -Wall -Wextra -Werror -O2 -Iinclude \
   tools/pillars_check.c lib/liblit.a -o /tmp/pillars_check
/tmp/pillars_check
```

`tools/bench.sh` uses hyperfine (`brew install hyperfine`) and measures one
shared A64 program advancing every core, weighted Hamming over all 128 slots,
and both together:

```sh
./tools/bench.sh
```

These are C-model numbers on one host core.

## Docs

- `docs/en/architecture.md` — the algorithmic-convergence rationale
- `docs/en/lit.md` — the state machine and its mathematical picture
- `docs/en/isa.md` — the A64 subset, memory, load/store, and exceptions
- `docs/en/vm.md` — the bare-metal VM and SoC, plus the QEMU/Linux roadmap
- `docs/en/qemu.md` — registering LIT as a QEMU CPU target and machine
