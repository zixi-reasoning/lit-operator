---
name: lit-c-subset
description: "LIT's C99-subset interpreter and flat bridge were deleted; only the LIT model and 128-core machine remain"
metadata:
  node_type: memory
  type: project
  originSessionId: 029df8ab-8a7d-443f-9b60-7a7acdfe3066
  modified: 2026-11-22T19:43:16.438Z
---

On 2026-11-22 the user rejected the CPython-bytecode port as "too low" and had it deleted. A static C99-subset interpreter briefly replaced it. On 2026-11-23 the user then said the C subset was also not useful, along with the bridge layer ("桥接层"), and ordered them removed. `include/lit_c.h`, `src/lit_c.c`, `include/lit_bridge.h`, and `src/lit_bridge.c` are deleted. `./sw/build.sh` compiled only `src/lit.c` at the time of this note; it now also compiles `src/lit_soc.c` and `src/lit_ooo.c`. The library exports the 128-core A64 machine, the SoC, the out-of-order controller, and the LIT graph.

Do not reintroduce Python/CPython bytecode, a C99 interpreter, a flat bridge layer, or "widening the language boundary." What remains is the LIT model: \(S=(X,F)\), \(T=(S,d)\), \(A_{t+1}=F(A_t)\), weighted Hamming, implemented as the 128-core official-A64 C machine. No `malloc`/`calloc`/`free` in the C product. See [[lit-style]] and [[lit-project-state]].
