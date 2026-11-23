# LIT's official AArch64 subset

[中文说明](../cn/isa.md)

This document describes one vCPU: a robot group of 128 A64 compute clusters
(lanes) plus the LIT graph held in the same register files, running over a
von Neumann memory bus with EL1 synchronous exceptions. It defines no private
instruction format and gives no A64 word a private meaning. Every executed
word is a real ARMv8-A A64 instruction; a word outside the subset halts the
group.

## 1. Machine structure

- 128 lanes execute every instruction together under one shared PC.
- Each lane has 31 general registers `x0..x30`, a stack pointer SP, NZCV
  flags, DAIF, and SPSR_EL1. The group has one program counter PC and one
  halt bit; EL1 `VBAR/ELR/ESR/FAR` are scalar vCPU state.
- Register number 31 is not a separate register: it is SP in the
  add/subtract-immediate and load/store base forms and XZR (reads 0, writes
  discarded) in the other forms.
- All lanes execute from one shared 64-bit address space. With RAM attached,
  the PC is a real RAM address and instructions are fetched from RAM; `prog[4096]`
  is a 16 KiB instruction window. Without RAM, the legacy mode treats the PC
  as an offset into `prog[]`.
- One group instruction is one clock: the PC is fetched once and issued to
  all lanes. There is no per-lane PC, early halt, or wait.
- Loads and stores address the same memory as fetch. There is no separate
  code memory. FP/SIMD is a compatibility subset (scalar S/D, Q/D/S access,
  vector integer ops, and BF16), not full AdvSIMD; EL0/EL1, the 4 KiB MMU,
  GICv2/GICv3, LSE, CAS/LL-SC, IRQ/FIQ, WFI/WFE, and the architected generic
  timer are implemented.

Register file size:

```text
128 lanes * 32 * 8 bytes  =  32,768 bytes  (general registers)
128 lanes * 32 * 16 bytes =  65,536 bytes  (SIMD&FP registers)
SP:      128 * 8          =   1,024 bytes
NZCV/DAIF: 128 + 128      =     256 bytes
SPSR:    128 * 4          =     512 bytes
PC:      1 * 8            =       8 bytes
```

The whole `M` is 127,800 bytes and lives in static storage. The SoC wrapper
adds a native 1 MiB RAM fallback and devices (`LitSoc` is 17,486,000 bytes,
about 16.7 MiB).
The PC and the attached-RAM size are 64-bit; a host may attach up to 8 GiB of
board RAM below the MMIO window at `0x2_0000_0000`, and the QEMU machine
still maps the 1 MiB fallback.

## 2. Official encodings, not a submachine

The `lit_a64_*` encoders produce only official A64 words. For example:

```text
mrs x3, mpidr_el1   = 0xD53800A3
hlt #1              = 0xD4400020
ret                 = 0xD65F03C0
```

No word gets a private meaning. The reference semantics are the C model in
`src/lit.c`.

## 3. Implemented instructions

### 3.1 System, control, and exceptions

| Instruction | Semantics |
|---|---|
| `NOP` | does nothing |
| hints and barriers | decoded as no-ops |
| `HLT #imm16` | halts the whole robot group; the immediate is not used |
| `MRS Xd, <sysreg>` | reads a system register (table below) |
| `MSR <sysreg>, Xn` | writes a writable system register |
| `SVC #imm16` | synchronous exception, EC `0x15`, ISS = imm16 |
| `BRK #imm16` | synchronous exception, EC `0x3C`, ISS = imm16 |
| `ERET` | returns to EL1 using ELR, SPSR, and DAIF |

System registers:

| Register | Access |
|---|---|
| `MPIDR_EL1` | read-only: `0x40000000 \| vcpu_id` (same in every lane) |
| `TPIDRRO_EL0` | read-only: lane id `0..127` (different in every lane) |
| `CurrentEL` | read-only: `4` (EL1) |
| `DAIF` | read/write; bits 9:6 are D,A,I,F |
| `VBAR_EL1` | read/write; vector base |
| `ESR_EL1` | read/write; syndrome of the last exception |
| `ELR_EL1` | read/write; preferred return address |
| `SPSR_EL1` | read/write; saved PSTATE |
| `FAR_EL1` | read/write; fault address |

`MPIDR_EL1` is the official vCPU-identity register; bit 30 is RES1. The id
sits in Aff2:Aff1:Aff0. It identifies the vCPU (`M`), not the lane: all 128
lanes of one M read the same value. Per-lane identity comes from the
read-only `TPIDRRO_EL0` register (`0..127`) or from lane registers, not from
MPIDR.

### 3.2 Immediates, bitfields, logical immediates

| Instruction | Notes |
|---|---|
| `MOVN/MOVZ/MOVK` | W form allows hw=0,1; X form allows hw=0..3 |
| `ADD/SUB/ADDS/SUBS #imm12{, lsl #12}` | Rn=31 reads SP; S=0, Rd=31 writes SP; S=1, Rd=31 writes XZR |
| `AND/ORR/EOR/ANDS #bitmask` | official logical-immediate bitmask decoding |
| `LSL/LSR/ASR #imm` | aliases of `UBFM`/`SBFM`; do not change NZCV |
| raw `UBFM`/`SBFM` | any legal bitfield word, including the `SBFX`/`UBFX`/`SBFIZ`/`UBFIZ` aliases |

Bitfield semantics follow the official rules:

- `imms >= immr`: source bits `imms:immr` move to the low end, the rest clear.
- `imms < immr`: the low `imms+1` source bits go to target bit
  `width-immr`, the rest clear.
- The `SBFM` sign bit is the top bit of the inserted field, not the field
  mask.
- `UBFM/SBFM` do not change NZCV. A logical immediate that is not a legal
  A64 bitmask pattern halts the group.

### 3.3 Register operations

| Instruction | Notes |
|---|---|
| `ADD/SUB/ADDS/SUBS Rd, Rn, Rm, shift` | shift may be LSL/LSR/ASR; ROR is a reserved encoding and halts |
| `AND/ORR/EOR/ANDS` | shifted-register forms with LSL/LSR/ASR/ROR |
| `BIC/ORN/EON/BICS` | inverted forms above; ROR is legal |
| `LSLV/LSRV/ASRV` | shift amount is `amount & 63` (W forms `& 31`) |
| `MADD/MSUB/MUL` | `Ra ± Rn*Rm`; MUL is Ra=XZR |
| `UDIV/SDIV` | division by zero returns 0; `INT_MIN / -1` returns `INT_MIN`; NZCV unchanged |
| `CMP/CMN` | aliases of SUBS/ADDS with Rd=XZR |
| `MOV/MVN` | aliases of ORR/ORN |
| `CSEL/CSINC/CSINV/CSNEG` | conditional select family, all 16 conditions |
| `ADR/ADRP` | PC-relative address; ADRP clears the low 12 bits |

A 32-bit (W) form clears the high 32 bits when writing a register. W-form
shifted-register instructions require an encoded shift below 32; a word with
bit 5 set is reserved and halts.

### 3.4 Branches

| Instruction | Notes |
|---|---|
| `B` / `BL` | imm26, ±128 MB; BL writes the return address to x30 |
| `B.cond` | all 16 condition encodings; 1111 is NV, legal but never taken |
| `CBZ/CBNZ Rt, label` | W form checks the low 32 bits; X form checks all 64 |
| `BR/BLR/RET Xn` | target comes from a register; `RET` defaults to X30 |

Condition codes:

```text
0000 EQ Z=1        0001 NE Z=0
0010 CS C=1        0011 CC C=0
0100 MI N=1        0101 PL N=0
0110 VS V=1        0111 VC V=0
1000 HI C=1 && Z=0 1001 LS C=0 || Z=1
1010 GE N=V        1011 LT N!=V
1100 GT Z=0 && N=V 1101 LE Z=1 || N!=V
1110 AL always     1111 NV never
```

`B.NV` is a legal encoding that never jumps; the Apple assembler accepts it
and native Apple arm64 execution confirms it does not branch.

### 3.5 Loads and stores

The CPU supports the common A64 integer addressing forms. `size` in the
table is the access width: byte (0), halfword (1), word (2), or doubleword
(3).

| Form | Instructions | Notes |
|---|---|---|
| unsigned offset | `LDR/STR Rt, [Xn, #imm12]` | offset = imm12 `<:size>`; supports signed loads with the same encoding class |
| unscaled | `LDUR/STUR Rt, [Xn, #simm9]` | signed byte offset, no scaling |
| pre/post-index | `LDR/STR Rt, [Xn, #simm9]!`, `LDR/STR Rt, [Xn], #simm9` | writes the updated base back to Xn (SP allowed) |
| register offset | `LDR/STR Rt, [Xn, Xm]` | index options LSL, UXTW, SXTW, SXTX; the S bit scales Xm by the access size |
| literal | `LDR Rt, label`, `LDRSW Rt, label` | PC-relative, reads the shared address space |
| pair | `LDP/STP Rt, Rt2, [Xn, #simm7]` | offset scaled by the access size; pre/post-index supported |
| signed pair | `LDPSW Rt, Rt2, [Xn, #simm7]` | two 32-bit loads sign-extended to 64 bits |

The signed single-register loads are:

```text
LDRSB Xt / LDRSB Wt   8-bit  sign-extended to 64 / 32 bits
LDRSH Xt / LDRSH Wt  16-bit  sign-extended to 64 / 32 bits
LDRSW Xt             32-bit  sign-extended to 64 bits
```

`PRFM` is accepted as a no-op because the machine has no data caches; a
reserved prefetch encoding still halts. LSE atomics
`LDADD/LDCLR/LDEOR/LDSET/LDSMAX/LDSMIN/LDUMAX/LDUMIN/SWP` are implemented
for 8/16/32/64-bit. `CAS` and `LDXR/STXR` (`LDAXR/STLXR`) are implemented
too; a store by any lane invalidates matching exclusive monitors. A pair
word with `opc=11`,
a signed pair that is not a load, an undefined signed-load combination,
and unallocated load/store classes all halt.

Base and target register rules:

- Rn=31 is SP for load/store addressing (both single and pair).
- Rt=31 is XZR: loads discard, stores write zero. In `LDP`, a target of 31
  loads into XZR and discards that half.
- SP writeback from pre/post-index forms is implemented.

Memory behaviour:

- RAM access is little-endian and byte-accurate even when unaligned.
- MMIO requires an aligned access of a width the device accepts; otherwise
  the bus rejects it and the access becomes a translation fault.
- An address outside RAM with no accepting device is a translation fault.

### 3.6 FP/SIMD and BF16 compatibility subset

Every lane has 32 128-bit vector registers. The implemented set is a
compatibility subset, not full AdvSIMD.

| Form | Instructions |
|---|---|
| access | `LDR/STR` Q/D/S with an unsigned scaled immediate |
| scalar FP | `FADD/FSUB/FMUL/FDIV` in S and D forms |
| move | `FMOV Dd,Xn`, `FMOV Xd,Dn`, `FMOV Sd,Wn`, `FMOV Wd,Sn` |
| vector integer | `ADD/SUB Vd.2D` and `.4S`, bitwise `AND/ORR/EOR Vd.16B` |
| BF16 | `BFCVT Hd,Sn` (merging), `BFCVTN/BFCVTN2 Vd.4H,Vn.4S`, `BFDOT Vd.2S/.4S` (vector and by element), `BFMLALB/BFMLALT Vd.4S` (vector and by element), `BFMMLA Vd.4S` |

Scalar S/D arithmetic uses the host round-to-nearest-even. FPCR rounding
modes, exception flags, and SIMD forms outside this table are not modeled;
a reserved FP/SIMD word halts the group like any other unallocated word.
BF16 narrowing uses round-to-nearest-even and keeps a nonzero NaN payload. The by-element `BFDOT` broadcasts a BF16 pair from Vm and the by-element `BFMLALB/BFMLALT` broadcast one BF16 half.
`BFDOT` and the matrix forms accumulate with ordinary FP32 multiplies and
adds. Scalar `BFCVT` merges the half into the low 16 bits of the vector
register; `BFCVTN` writes the low 64 bits and clears the upper half, while
`BFCVTN2` writes the upper half and preserves the lower half.

`ID_AA64PFR0_EL1` reads `0x00110011` (EL0/EL1, FP, AdvSIMD), and
`ID_AA64ISAR1_EL1` reports the BF16 field `[47:44]` as 1 (FEAT_BF16).
Advertising AdvSIMD describes this compatibility subset; it does not claim
the full AdvSIMD instruction space.

## 4. NZCV

- `ADDS/SUBS/CMP/CMN`: N is the result sign, Z is result-zero, C is the
  addition carry (no borrow on subtraction), V is signed overflow.
- `ANDS/BICS`: write N and Z, clear C and V.
- Other instructions do not change NZCV, including `CSEL` family and loads.

## 5. SP and XZR

A64 has only 31 general registers. The meaning of number 31 depends on the
instruction form:

- add/subtract-immediate: Rn=31 reads SP; S=0, Rd=31 writes SP; S=1, Rd=31
  is XZR and does not write.
- load/store base: Rn=31 is SP, including writeback.
- Other implemented forms: 31 is always XZR, reads 0, writes discarded.

SP is a separate register, not `x[31]`. The host interface is
`m_set_sp`/`m_get_sp`. Because loads and stores now exist, SP is a real
stack pointer: `STP x29, x30, [sp, #-16]!` and the matching `LDP` work.

## 6. Memory, fetch, and alignment

With RAM attached (`m_attach_memory`):

- PC is a 64-bit byte address; it must be 4-byte aligned and below
  `mem_size`.  A host-backed RAM may therefore exceed 4 GiB.
- The CPU fetches through a 16 KiB window. When the PC is outside
  `[icache_base, icache_base + 16384)`, the window is refilled from RAM at
  `pc & ~0x3FFF`. This is a cache, not a separate code space.
- A store into the current window clears its valid bit, so the next fetch
  sees the new bytes. Self-modifying code works.
- Branch targets are checked the same way. `BL`/`BLR` writes x30 before
  checking the target; on a bad target the link write stands and only PC
  freezes.
- Without RAM, the legacy mode checks `pc < prog_len*4` and indexes
  `prog[]` directly.

An unrecognised word halts the group unless a vector table is installed, in
which case it takes an undefined-instruction exception. A misaligned PC or
a fetch outside RAM is an instruction abort when a vector exists. A mixed
`B.cond`/`CBZ`/`CBNZ` predicate or a mixed indirect target is a control
divergence and takes EC `0x00`, ISS 0, ELR = the branch word.

## 7. EL0/EL1 exceptions

- From EL1, synchronous exceptions use `VBAR_EL1 + 0x200`, IRQ `+0x280`,
  and FIQ `+0x300`. From EL0 the vectors are `+0x400` (synchronous),
  `+0x480` (IRQ), and `+0x500` (FIQ). EL0 and EL1 are implemented; there
  is no EL2/EL3.
- `SCTLR_EL1.M` enables a 4 KiB stage-1 translation regime. `TTBR0_EL1`
  and `TTBR1_EL1` select lower/upper VA ranges, `TCR_EL1` supplies T0SZ/
  T1SZ, and `MAIR_EL1` is stored but the model has no cache attributes.
  Translation, access-flag, permission, UXN/PXN, and alignment faults are
  reported through DFSR/IFSC; a 4 KiB granule and up to 48-bit VA are
  accepted.
- PSCI is available in Linux mode over `SMC`/`HVC`: `PSCI_VERSION`,
  `CPU_ON`, `AFFINITY_INFO`, `SYSTEM_OFF`, and `SYSTEM_RESET`.
- Async IRQ/FIQ are level-sensitive vCPU inputs. The group takes one at
  an instruction boundary only when every lane has the matching DAIF bit
  clear; a mixed mask defers it. `WFI` parks the group until an interrupt
  is pending; `WFE` also wakes on a posted `SEV` event. `m_set_irq`/
  `m_set_fiq` are the host/board inputs.
- The architected generic timer exposes `CNTFRQ_EL0`, `CNTPCT_EL0`,
  `CNTVCT_EL0`, and the physical/virtual `TVAL/CTL/CVAL` registers. Its
  level is a per-vCPU GIC PPI; the GIC then drives the IRQ line, so GIC
  enable, priority, and PMR semantics apply. A timer interrupt is level
  sensitive and is not cleared by exception entry.
- LSE atomics `LDADD/LDCLR/LDEOR/LDSET/LDSMAX/LDSMIN/LDUMAX/LDUMIN/SWP`,
  `CAS`, and `LDXR/STXR` (`LDAXR/STLXR`) are implemented for 8/16/32/64-bit.
- A vector table is installed by writing `VBAR_EL1`. It must be 8-byte
  aligned and inside executable memory. A same-EL synchronous exception
  jumps to `VBAR_EL1 + 0x200`.
- On entry the vCPU stores scalar `ELR_EL1`, `ESR_EL1`, `FAR_EL1` and each
  lane's `SPSR_EL1` (saved PSTATE), and sets every lane's `DAIF` to ones.
- `ERET` restores the shared PC from `ELR_EL1` and each lane's NZCV/DAIF
  from its own SPSR, then continues at EL1.

`ESR_EL1` format:

```text
bits 31:26  EC    exception class
bit  25     IL    1 = 32-bit instruction
bits 24:0   ISS   syndrome
```

| Cause | EC | ISS |
|---|---|---|
| `SVC #imm16` | `0x15` | imm16 |
| `BRK #imm16` | `0x3C` | imm16 |
| undefined word | `0x00` | 0 |
| data abort | `0x25` | DFSC in 5:0, bit 6 = write |
| instruction abort | `0x21` | IFSC in 5:0 |

Fault status codes used here: `0x05` translation fault (unmapped address or
rejected MMIO) and `0x21` alignment fault. A write abort sets ISS bit `0x40`.
Example: a store to an unmapped MMIO address produces
`ESR = 0x96000045`.

`SPSR_EL1` uses the A64 PSTATE layout:

```text
bits 31:28 NZCV
bits 9:6   DAIF
bit  5     M = 1  (EL1h: SP_EL1)
bit  4     M = 0
```

`VBAR_EL1 == 0` (or an unusable vector) means no handler is installed; the
group halts instead of taking the exception and does not record ESR/ELR/FAR.
This preserves the legacy contract where any fault simply halts. A memory
abort is reported for the lowest faulting lane: earlier lane effects stand,
later lanes do not execute, and FAR/ESR describe that lane.

## 8. Graph and A64 share one register file

The graph is not another state layer. `x0..x3` are the whole graph state;
`x4..x30` remain ordinary A64 scratch:

```text
x0   V[i]                potential
x1   src[i]              source slot
x2   gain[i]             gain (the mapping F for this slot)
x3   weight[i]           Hamming weight
```

Each slot has exactly one in-edge. One transition is the potential
multiplied by the mapping, assigned straight to the out-edge:

```text
V_next[i] = oldV[src[i]] * gain[i]
```

There is no summation, combine rule, XOR, or product mode. `x1` picks the
source and `x2` the gain. `m_graph_init` sets an identity source, gain 0,
and weight 1.

One `m_step()` is one unified machine step:

1. snapshot the old V and `x3`;
2. compute `V_next` for every slot from the old V and the current
   `x1`/`x2`; the graph assignment is global over all 128 slots;
3. issue one A64 instruction on the whole group (one fetch, all lanes);
4. install `V_next` into `x0` of every lane and compute the weighted
   Hamming distance over all 128 slots. The A64 writes of step 3 already
   landed there; commit does not replay them.

An A64 write to `x1`/`x2` is the live reconnection mechanism: written this
cycle, read next cycle. There is no separate "reconnect" instruction or
device. An A64 write to `x0` is visible to this cycle's instruction but the
graph commit overwrites it at the end of the cycle. Cross-slot reads are done
by the graph, not by the A64 data path, and do not change any A64 encoding.
A group halted at the cycle boundary opens no cycle; a group that halts
during the cycle still commits that cycle's transition and then raises
`done`. A collapse F reaches the collapsed state for all 128 slots in one
step. A host may split this cycle with `m_cycle_begin`, `m_cycle_step`, and
`m_cycle_commit`; the graph result (V and distance) is identical to
`m_step`. The cycle snapshot is per M, so two M instances may have cycles
open simultaneously, but calls for one M must be serialized because its
register file and 16 KiB fetch window are shared.

The SoC boots the identity graph with `V[0] = 1`, so the canonical one-hot
state survives until ordinary A64 code writes `x1`/`x2`.
