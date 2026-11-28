# Lit

**开发中。香草算子开发中，欢迎枚举找答案。**

Lit 是一个“无脑”的搜索算子。产品只有两样东西：LITCORE 和香草算子
（Vanilla operator），以及它的 DO 树。没有模型，没有神经网络，没有
Python，没有 agent 包装。机器属于物理机器；夹在算子和金属之间的东西
都只是 host driver，不是产品。

## 两个核

### LITCORE — `lit/lit_core.c` / `lit/lit_core.h`

LITCORE 是 LIT 算子：一个无脑、硬停机的代数核心。VF 状态、重连、严格
小于加权汉明、L mask、cluster。`LIT_FLAT=6`，一次 tick 施加 F^64；
`LIT_HALT=65` 是硬上界，一次 run 最多 65 tick，即使请求更多也一样。
它从不解释符号的含义：broadcast、compute、reduce、rewire、repeat。
**语义不准动。**

### 香草算子 — `lit/vanilla_operator.c` / `lit/vanilla_operator.h`

香草算子（Vanilla operator）是暴力枚举，最原始的方法。一次 DO 是一根
wire 或一次 load；`do(X=x)` 是因果干预，不是观察。每个 DO 节点在
state pool 里有一份机器 V；DO 树就是反事实世界树。

- DO node arena：稳定的分块树，指针不会因为扩容失效。
- state pool：每个节点一份机器 V；恢复就是从池里拷贝。
- BFS 前沿：一层就是一个普通向量；整层展开，下一层，交换。
  没有堆，没有队首弹出，没有 DFS。
- 没有 metadata hash，没有游戏，没有 ARC。

## DO 树与 C 数组

`vanilla_tree` 是一棵压平的高维 C 数组：

```c
typedef struct {
    uint32_t n;
    uint32_t words;
    uint32_t *parent;    /* UINT32_MAX = root */
    uint32_t *op;
    uint32_t *depth;
    uint32_t *state_id;
    uint64_t *state;     /* n * words */
} vanilla_tree;
```

`vanilla_tree_flatten` 把 DO arena 和 state pool 压平；
`vanilla_tree_save` / `vanilla_tree_load` 读写二进制 sidecar；
`vanilla_tree_write_c` 生成一个 `static const` 的 C 源文件。

权重是这棵树，不是一条背下来的动作路径。整棵树、每个节点的 V、每个
节点的 DO 操作，都在一个 C 数组里。

## 构建

只有库，没有可执行文件；host adapter 在外面，不在产品树。

```sh
cc -O2 -std=c11 -Wall -Wextra -c lit/lit_core.c lit/vanilla_operator.c
```

## API 速览

```c
lit_do_arena tree = {0};
lit_state_pool states = {0};
lit_frontier frontier;
lit_frontier_init(&frontier);

lit_do op = { .kind = LIT_DO_LOAD, .value = action };
lit_donode *n = lit_do_alloc(&tree, NULL, &op, 0);

uint32_t state_id;
lit_state_pool_capture(&states, V, words, &state_id);
n->state_id = state_id;

lit_frontier_push(&frontier, node_index);

vanilla_tree t;
vanilla_tree_flatten(&t, &tree, &states);
vanilla_tree_write_c(&t, "vanilla_tree.c", "vanilla_tree");
```

调用者提供 V、动作、oracle；算子只负责枚举、记忆、压平。

## 目录

```
lit/lit_core.c / lit/lit_core.h              LITCORE
lit/vanilla_operator.c / .h                  香草算子：DO arena、
                                             state pool、BFS frontier、
                                             C 数组
```

## 状态

- LITCORE 语义稳定：`LIT_FLAT=6` / `LIT_HALT=65` 不准改。
- 香草算子的 DO arena、state pool、BFS frontier、C 数组已经稳定。
- host adapter、search driver、新玩法开发中；产品树里不放游戏、不放
  基准、不放 host。
- **欢迎枚举找答案。** 带一个可复现的 V / 动作 / oracle 来开 issue 或
  PR；越原始越好。

The machine belongs on the physical machine. No Python, no UML, no
third-party Linux port, no build harness, no samples, no agent wrapper,
no prompt packaging. Just the operator and its DO tree.
