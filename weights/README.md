# LITOperator causal tree

Two snapshots of the same append-only tree:

- `LITOperator-community_open_pretrain.safetensors` — the data pass over
  `lerobot/community_dataset_v3`: 635,998 nodes, 318,269 open.
- `LITOperator-community_open_selfboot.safetensors` — three minutes of
  open-set self-bootstrap on top of the data pass: 666,327 nodes
  (+30,329), same 318,269 open frontier.

Format: safetensors, one tensor per node field (`parent`, `act_*`,
`key_*`, `g`, `depth`, `goal`, `dead`, `open`). License: MIT.

Load a snapshot with the C core:

```c
lit_search *s = lit_search_load_safetensors(&host, path);
```

or inspect it with `demo/tree_io.py` (numpy). The tree is append-only:
a node index is stable across snapshots. Duplicate keys are intentional
in an open-set tree (a sampled counterfactual can land on a seen state).
