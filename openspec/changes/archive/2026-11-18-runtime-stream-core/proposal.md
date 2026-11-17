## Why

基础设施（协程库/执行器/帧池/token 准入/错误/能力/生命周期）、平台抽象接口、时间映射就绪后，需要落地运行时流核心：把时间线编译成持久 DAG、以 token 驱动多轨并行执行与有序合成、以槽位背压约束内存、以 epoch 支持取消——这是「时间线变成屏幕上的帧」的骨架。播放与导出必须是两张独立图但行为统一，行为契约在此定型。

## What Changes

- 实现流模型与构建器：从时间线生成每轨一条持久链，末端汇入合成阶段。
- 实现增量重建：仅更新受影响链，无关编辑复用节点与解码资源。
- 实现 clock-paced `TokenPump`（含启动 warmup 预卷相位）与槽位背压。
- 实现多轨扇出与 join 汇合、合成阶段的有序消费。
- 实现 epoch 取消与 RAII 槽位守卫、缺失/失败结果语义与占位策略。
- 实现播放输出阶段（呈现调度、迟到丢帧）与导出输出阶段（sink-paced 窗口、有序提交）。

## Capabilities

### New Capabilities

- `runtime-frame-graph`: 运行时 DAG 的编译、节点接口、token 传播、多轨扇出与汇合、槽位背压、播放与导出两种输出策略、结果确定性。
- `playback-clock`: 本 change 承载其中「seek 取消语义」「截止时间」两块需求（传输状态与时钟源实现由 playback-sync change 补齐）。

### Modified Capabilities

（无）

## Impact

- 新增流模型、TokenPump、扇出/join、合成有序消费、输出阶段的实现（平台无关核心层）。
- 依赖 runtime-infra（token 准入、错误/追踪、生命周期）、platform-abstraction（mock 渲染器驱动单测）、timeline-mapping（token 动态解析）。
- 被 video-compose-export（合成/输出阶段实体）、playback-sync（Transport/时钟源对接 pump）依赖。
- 播放与导出为两张独立图实例，由同一编译器与同一套节点实现生成；统一锚点是编译源头而非共享实例。
