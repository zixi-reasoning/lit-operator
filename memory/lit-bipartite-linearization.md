---
name: lit-bipartite-linearization
description: "LIT's src/gain arrays are bipartite-graph linearization (二分图线性化), an old informatics-Olympiad trick for storing a dense N×N transition matrix in two small arrays; it is not a bipartite graph"
metadata:
  node_type: memory
  type: project
  originSessionId: 7b344f12-1212-48f4-86ed-fc3018d88d7f
  modified: 2026-11-23T09:41:40.360Z
---

User correction on the src/gain representation: "你不是有个VF的二分图，用2根小数组去做一个动态转移图吗？这是一个技巧，叫二分图线性化，是一个很古老的信奥赛技巧。如果你存N×N稠密矩阵，你会存爆。你更多的是用二分图下标技巧，逐渐算这个东西可以。这虚拟机并没有背叛公式，它只是用了一个技巧…好多人看到这个二分的src和gain的数组，发现怎么变成二分图了？其实不是二分图，其实就是个矩阵换了个存储方式，是在打信奥赛的时候很常见的一个技巧。"

Correct explanation now in `docs/en|cn/architecture.md` §7.1 and `docs/en|cn/lit.md`:

- The transition is a dense N×N matrix `M`, `M[i][j]` = gain from old slot j to new slot i, so `V'_i = sum_j M[i][j] V_j`.
- LIT's transition has exactly one in-edge per slot, so each row has one nonzero entry `(src[i], gain[i])`. Store the two length-N arrays instead of N² coefficients: `V'_i = V[src[i]] * gain[i]`.
- This is bipartite-graph linearization, an OI/信奥赛 edge-list/index trick: O(N²) storage becomes O(N), one transition becomes O(N) indexed multiplies; zero coefficients are never stored.
- The "bipartite" view (old slots on one side, new slots on the other) is only a drawing. The stored object is two 128-entry arrays — in practice harts' `x1`/`x2` registers — not a graph data structure.
- It does not betray `S=(X,F)`: `X` is still `V`, `F` is the matrix, and the arrays are a compact exact encoding of the chosen restricted linear `F` (one source per target). A general dense linear map would need a different machine.

**Why:** the user wants this technique named and defended against the misreading that LIT "became a bipartite graph" or abandoned its formula.

**How to apply:** keep this explanation in both language docs when discussing the graph; describe it as compressed matrix storage / linearization, not as a bipartite graph. Related: [[lit-dynamic-graph]], [[lit-formal-core]], [[lit-broadcast]].
