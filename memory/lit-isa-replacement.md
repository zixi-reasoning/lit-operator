---
name: lit-isa-replacement
description: 2026-11-23 decision — 128 cores run real 32-bit AArch64 words with per-core PC; no custom sub-machine; SAT3 removed
metadata:
  node_type: memory
  type: project
  originSessionId: 029df8ab-8a7d-443f-9b60-7a7acdfe3066
  modified: 2026-11-22T19:43:28.842Z
---

On 2026-11-23 the user rejected the old 64-bit custom ISA as bloated and required a modern, officially documented instruction set. The chosen landing is 128 cores, each with `x0..x30`, SP, NZCV, PC, and halted state, all reading one shared program of real 32-bit AArch64 instruction words. Cores may diverge because each has its own PC.

The user initially said 128,256 cores, then accepted that this is unrealistic and ordered a 128-core design. All product descriptions and `LIT_N` use 128; no 128K references remain. The tape-out plan was abandoned on 2026-11-23, and the HDL/RTL was deleted the same day; the 128-core C machine remains the product.

Hard requirement: these must be official A64 encodings, not a private sub-machine. A made-up encoding would not be real AArch64 semantics. Unsupported or reserved words must halt the core, never receive private meanings.

Core identity uses `MRS Xd, MPIDR_EL1`, returning `0x40000000 | core_number` (Aff2:Aff1:Aff0). An earlier note said `TPIDR_EL0`; that was wrong and was replaced by MPIDR.

Scope of the 2026-11-22 landing (superseded later the same day): integer data processing, branches, NOP/HLT, and that one system register. Load/store, attached RAM, EL1 exceptions, and the SoC were added later; SP is now a real stack pointer. EL0/EL1 and an FP/SIMD/BF16 compatibility subset are now present; EL2/EL3 and full AdvSIMD are still absent.

SAT3 was deleted on the user’s instruction. It is not part of this ISA and no longer exists in the repo.

The reference implementation is now C only: `src/lit.c` and `include/lit.h`. There is no RTL, test bench, or Makefile; a backup of the deleted RTL is at `/tmp/TypeBall-rtl-backup-20261123.tar.gz`. See [[lit-project-state]] for the C API and Hamming view.
