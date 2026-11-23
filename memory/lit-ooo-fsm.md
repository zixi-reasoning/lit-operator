---
name: lit-ooo-fsm
description: "Out-of-order execution in LIT is a four-state predecessor-count FSM (READY/ISSUE/EXEC/COMMIT), not a heuristic; implemented as lit_ooo with lowest-index issue and in-order commit"
metadata: 
  node_type: memory
  type: project
  originSessionId: 7b344f12-1212-48f4-86ed-fc3018d88d7f
  modified: 2026-11-23T10:01:29.842Z
---

**2026-11-23 user direction: make out-of-order execution a finite-state machine driven by predecessor counts, not a heuristic scheduler.** Quote: "把乱序执行做成一个有限状态机，再用前驱关系控制状态推进…乱序执行不要乱写启发式，直接把状态命名到操作码里面。" The machine is already a point-to-point evolving dynamic graph; enumerate it.

Design implemented in `include/lit_ooo.h` + `src/lit_ooo.c`:
- `typedef enum { LIT_OP_READY, LIT_OP_ISSUE, LIT_OP_EXEC, LIT_OP_COMMIT } LitOpState;` — no fifth WAIT state.
- For op `f_i`, `p_i = |Pred(f_i) \ D_t|`; it is eligible only when `p_i = 0`. A predecessor is spent at **commit**, not at EXEC.
- Three separate decisions: predecessor relation = may it execute; deterministic rule = which first; commit rule = when architectural.
- Policy is exactly "lowest-numbered eligible op"; commit retires from the window head in op order. Execution order may differ from commit order.
- External holds model an older in-flight predecessor outside the window and count in `p_i` until released.
- Stall returns -1 for a cycle or an unresolved external hold.

The layer fits LIT without changing `V_{t+1}=V_tF_t`: the broadcast and V snapshot make every slot's operands available at the cycle boundary, so slot ops have `p_i=0` and can be enumerated in any order. The current machine issues one A64 instruction per hart per cycle, so it has no multi-instruction window yet; do not add a graph mode bit or MMIO page to "enable" OoO, and do not silently change the one-instruction-per-cycle contract. `tools/ooo_check.c` (`ooo: 0 failures`) checks the diamond A→C→E, B→C, D→F, out-of-order issue [1,3,0,2] with in-order commit [0,1,2,3], external holds, cycle detection, 128-op limit, and repeatability. See [[lit-project-state]], [[lit-vm-roadmap]], [[lit-broadcast]].
