## Why

现有 `StageResult`、`Token`、`Flow` 与 `FlowCompiler` 把「一帧视频」写死在公共骨架里，`PlayerGraph` 又按轨道独占读取器；直接塞入音频会混淆样本区间与帧语义，也无法保证音视频共享游标和 seek/speed 的一致性。需要先完成视频侧类型化重构与公共 Source/epoch 契约，再让后续 `audio-flow` 复用骨架而不是硬套视频结果。

## What Changes

- **BREAKING（仅内部核心 API）**：将请求公共控制面与载荷拆分为 `TokenContext`、类型化 `VideoToken/VideoResult`，并把 Stage、Flow、FlowBuilder、FlowCompiler 重构为可复用的类型化骨架；现有视频帧、图层、取消、背压、合成与汇点行为保持不变（播放节奏除外，见时间线位置与迟到丢弃一条）。
- 建立明确的 `VideoStage/VideoFlow` 视频契约，视频仍由协程按帧驱动；不把音频样本、实时回调或音频混音语义引入视频阶段。
- 将 `PlayerGraph` 定位为 editor/player 的组合根而非某一张 DAG：持有 `VideoFlow`、`SourceRuntimeRegistry` 与 epoch 协调者，为后续独立 `AudioFlow` 提供装配和生命周期边界。
- 新增按 `SourceId` 管理的唯一 `MultiStreamReader` 与 `SourceGate`，串行化 read/seek/flush 事务；多轨引用同一素材时不再按 TrackId 隐式各开文件。共享读取器具备按 Source 的有界缓存预算、未订阅流处理与可中断定位，使预算压力与 barrier 定位的行为可界定。
- 播放态视频请求改由统一时间线位置解析：按单调墙钟推进、落后时选择最接近的帧并允许丢弃迟到帧，不通过累加已处理帧数推进时间；导出仍按时间线映射逐帧产出。
- 建立以 Transport epoch 为唯一代次权威的双图 barrier 契约：作废旧请求、停顿两路生产者、共享读取器一次定位/刷新、清理两路状态后再恢复；mute/solo 与纯参数更新不换 epoch。
- 视频图只编译视频轨；保留增量轨道编译、Executor 调度、指标、取消和播放/导出确定性，并补充共享 Source、多游标与代次回归测试。

## Capabilities

### New Capabilities

- `video-flow`: 定义视频类型化图、PlayerGraph 组合根、共享 SourceRuntimeRegistry/SourceGate 与跨图 epoch barrier 的公共契约。

### Modified Capabilities

- `runtime-frame-graph`: 公共 DAG 从仅支持帧 Token/StageResult 调整为共享控制面加类型化请求/结果；视频侧既有逐帧、背压、合成与双 Sink 语义不变。

## Impact

- **核心运行时**：`core/runtime` 的 Token、Stage、Flow、FlowBuilder、FlowCompiler 及相关测试需要类型化迁移；这是内部 API 重构，不改变编辑器对外的纯视频行为。
- **播放器装配**：`PlayerGraph` 从单图编译器扩展为组合根，TrackRuntime 的读取器所有权迁移到 SourceRuntimeRegistry；后续 `audio-flow` 依赖本 change，实施顺序必须先于音频阶段接入。
- **容器边界**：FFmpeg 类型仍只出现在 `ffmpeg/` 与适配实现中，核心和 editor 公共头不得暴露 libav 或平台 SDK 类型；所有代码保持 C++20，IO/解码等待使用协程。
- **关联 changes**：`playback-sync` 已归档，其 Transport 与名义 CFR 时钟是本 change 4.x 的前置，墙钟位置推进与丢帧在 4.6/4.7 补齐；`audio-export` 后续复用同一 Source/离线视频骨架。真机音频后端、音频阶段与 AAC 编码不在本 change 内。
