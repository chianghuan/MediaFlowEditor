## Why

运行时执行层的工程骨架与基础组件（协程运行库、Executor、帧池，原 change 任务 2.1–2.7）已落地并归档，但后续所有流核心与阶段实现还依赖四块尚未完成的基础设施：token 准入、错误与追踪、能力注册、生命周期管理。先补齐这层，才能开始搭建流核心。

## What Changes

- 实现 `Token` 与槽位/窗口准入控制：在途 token 数量作为唯一流控手段，异常与取消路径必须归还槽位。
- 实现错误码/expected 结果类型、日志与 token 级追踪：一次请求可串起完整调用链日志。
- 实现能力查询与后端工厂注册机制：未注册能力返回明确错误而非崩溃。
- 实现模块生命周期：prepare 阶段资源预热（幂等）与关停顺序（拒绝新任务、排空、回收执行器）。

## Capabilities

### New Capabilities

（无——本 change 为基础设施实现，行为契约由后续 runtime-stream-core 等承载运行时语义的 capability 定义。）

### Modified Capabilities

（无）

## Impact

- 新增 `src/mediaflow/core/` 下 token 准入、错误/日志/追踪、能力工厂、生命周期模块。
- 依赖已归档 change 提供的 `Task<T>`、Executor 家族、`FrameRef`/帧池；被 runtime-stream-core、video/audio 各阶段 change 依赖。
- 遵守项目跨平台约束：核心代码平台无关，不包含平台 SDK 头文件。
