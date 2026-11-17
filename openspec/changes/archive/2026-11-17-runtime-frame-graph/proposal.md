## Why

时间线数据模型目前只是静态数据，引擎缺少运行时执行层的地基。本变更作为整个运行时的第一阶段，只落地工程骨架与基础组件包装，为后续按阶段拆分的运行时 change（流核心、平台接口、视频/音频阶段、时钟与同步）提供公共基础。

## What Changes

- 建立三层目录结构（平台无关核心 / 平台抽象接口 / 平台后端）与测试目录，配置 C++20 协程与测试/静态检查基础设施。
- 实现协程运行库：`Task<T>`、取消令牌、`when_all`、测试用同步等待。
- 实现 Executor 家族：`InlineExecutor`、`ThreadPoolExecutor`、`SerialExecutor`（strand）、平台队列执行器包装、`TimerExecutor`。
- 实现按 token 池化的协程帧分配器与 `FrameRef`、帧池、通用缓冲句柄抽象。

## Capabilities

### New Capabilities

（无——本变更为基础设施实现，运行时行为契约由后续拆分 change 的 capability 定义（runtime-frame-graph、playback-clock、audio-graph-sync）。）

### Modified Capabilities

（无）

## Impact

- 新增 `src/mediaflow/core/` 协程运行库、执行器家族、帧池基础设施与测试目录骨架。
- 被全部后续运行时 change 依赖：runtime-infra（token 准入/错误/能力/生命周期）、platform-abstraction、timeline-mapping、runtime-stream-core、video/audio 各阶段、playback-sync。
- 本变更的 design.md 作为决策冻结历史保留；各后续 change 的 design.md 拷贝了所需决策。
