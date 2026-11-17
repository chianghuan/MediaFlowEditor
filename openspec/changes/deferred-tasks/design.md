## Context

本 change 不产生代码，也不改变任何行为契约。它是跨 change 的挂起任务池：记录因依赖未定型而无法在所属 change 内闭环的实施任务，避免把「推迟」留在已归档的 change 里。

## Goals / Non-Goals

**Goals:**

- 每项挂起任务可追溯到来源 change 与阻塞依赖。
- 依赖就绪后可直接按任务项执行，无需回读已归档 change。

**Non-Goals:**

- 不定义新的运行时行为，不新增 spec delta。
- 不承诺排期，也不替代来源 change 的设计文档。

## Decisions

- **用独立 change 而非 TODO 列表**：OpenSpec 的任务与归档状态按 change 管理，挂起项留在原 change 会让该 change 永远无法归档；独立池能让来源 change 完整归档，同时保留任务可执行性。
- **`skip_specs: true`**：任务本身是已有能力的实现补齐（如 `runtime-frame-graph` 的可观测性），行为契约不变，因此不创建 delta spec。
- **任务项内写清阻塞依赖**：恢复条件写在任务描述里，而不是依赖外部说明，保证单项可独立判断是否可开工。

## Risks / Trade-offs

- [池中的任务长期无人认领] → 每个任务在描述里注明依赖子系统，对应 change 启动时一并核对。
- [与来源 change 的编号混淆] → 任务采用本 change 自己的编号，并在小节标题注明来源（如「源自 runtime-stream-core 5.10」）。
