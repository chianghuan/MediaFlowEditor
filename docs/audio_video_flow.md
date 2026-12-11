# MediaFlow 音视频双图架构

**已落地架构：复用图的骨架，分离音视频的 typed 执行契约，音视频与各轨道各自独占独立容器读取器。**

> **架构演进说明**：`PlayerGraph` 仍作为音视频双引擎的统一协调根（统一 `FlowEpochBarrier`、时钟与生命周期管理）。其中**视频侧 `editor::VideoFlow`** 已演进为 [render_plan_architecture.md](render_plan_architecture.md) 中的 `RenderPlan + FrameGraphExecutor + ClipSessionManager + ClipDecoder + FrameSink` 架构；**音频侧 `editor::AudioFlow`** 继续沿用下文所述的 `BasicFlowCompiler` + `AudioFlowGraph` 持久图骨架。

> 本文同步反映当前已落地的 `VideoFlow`、`AudioFlow`、`PlayerGraph`、`PlaybackClock` 与 Windows WASAPI 音频后端实现，并明确区分仍在规划中的演进项（如 WSOLA 变速不变调、移动端原生后端与 Filament GPU 渲染）。

## 1. 方案选择

音频和视频可以放进同一张 Flow，也可以由 `PlayerGraph` 统一装配两张独立 Flow：

| 方案 | 必要改造 | 主要问题 |
| --- | --- | --- |
| 单一 AVFlow | 把帧 Token 泛化为时间区间请求，把视频结果泛化为通用媒体结果 | 视频节点被迫感知音频载荷；帧与样本区间、背压与 Sink 语义混杂，容易退化成大量模式分支 |
| 独立 `VideoFlow` + `AudioFlow`（采用） | 提炼公共模板 DAG 骨架，统一 `TokenContext` 与 `FlowEpochBarrier`，分别定义音视频请求、结果和 Sink | 需在会话层协调双图代次切换与音画时钟同步 |

这里的独立不是复制两套 DAG 实现：连接、环检测、Executor 调度、取消检查、指标打点和增量编译全部复用公共模板骨架；分离的是媒体载荷、执行粒度、线程池资源与终端 Sink 语义。

## 2. `PlayerGraph` 的含义

`PlayerGraph`（[player_graph.hpp](../src/mediaflow/editor/player_graph.hpp)）表示“一次 player 会话的图组合与控制协调根”，负责：

- 持有 `VideoFlow` 与可选的 `AudioFlow` 及其编译产物；
- 持有统一的 `FlowEpochBarrier`，在每次代次突变时按固定阶段编排双图复位；
- 透传 `compile(PlayerContent)`、`abort_in_flight(bool permanent)` 与 `shutdown()`，按轨道类型把统一 `Timeline` 分发给视频图和音频图。

## 3. 复用骨架，分离 typed 契约

公共模板骨架（头文件模板实现）：

```cpp
template <class TokenT, class Result> class BasicStage;         // stage.hpp
template <class TokenT, class Result> class BasicFlow;          // flow.hpp
template <class TokenT, class Result> class BasicFlowBuilder;   // flow_builder.hpp
template <class TokenT, class Result> class BasicFlowCompiler;  // flow_compiler.hpp

using VideoStage = BasicStage<VideoToken, VideoResult>;         // video_stage.hpp
using VideoFlow = BasicFlow<VideoToken, VideoResult>;           // video_flow.hpp
using AudioStage = BasicStage<AudioRequest, AudioResult>;       // audio_stage.hpp
using AudioFlowGraph = BasicFlow<AudioRequest, AudioResult>;    // audio_flow.hpp
```

公共控制面（[request.hpp](../src/mediaflow/core/runtime/request.hpp)）：

```cpp
struct TokenContext {
  TokenId id = 0;
  std::uint64_t epoch = 0;
  double speed = 1.0;
  OutputKind output_kind = OutputKind::playback;
  std::chrono::steady_clock::time_point deadline{};
  CancelView cancel;
  const IMediaClock* clock = nullptr;
  std::chrono::nanoseconds late_drop_threshold{0};
  bool immediate_present = false;
};
```

### 3.1 公共部分

- 节点所有权、输入连接、重复输入与环检测（`BasicFlow` / `BasicFlowBuilder`）；
- 非虚执行入口中的 Executor 切换、`CancelView` 自动取消检查和 `Metrics` 分阶段耗时采集（`BasicStage`）；
- 轨道链增量复用与单汇点编译（`BasicFlowCompiler`，支持 `TrackChainFactory`、`CompositorFactory`、`SinkFactory`）；
- `TokenContext`、`TrackId`、`ClipId`、`SourceId`、`FlowEpochBarrier`、`PlaybackClock`。

### 3.2 视频契约

`VideoToken`（[video_token.hpp](../src/mediaflow/core/runtime/video_token.hpp)）表达一个帧时刻，包含 `TokenContext`、`timeline_ts`、`active_tracks`、`clip_plan`、`clips`、`scrub` 以及播放态迟到早停判断 `expired_for_playback()`。`VideoResult`（[video_result.hpp](../src/mediaflow/core/runtime/video_result.hpp)）只携带视频所需的 `StageStatus`、`FrameRef`、`LayerSample` 与 `StageError`。

视频由空槽背压驱动（`TokenAdmission` + `TokenPump`），消费端在 `PreviewSinkStage` 按 `TokenId` 保序并由 `TimerExecutor` 对齐主时钟节律上屏；离线导出则直接接入 `VideoEncodeStage`。

### 3.3 音频契约

`AudioRequest` / `AudioResult`（[audio_request.hpp](../src/mediaflow/core/runtime/audio_request.hpp)）：

```cpp
struct AudioRequest {
  TokenContext context;
  SampleRange range;
  AudioFormat output_format;
  std::vector<TrackId> active_tracks;
  bool clip_plan = false;
  std::vector<AudioClipRequest> clips;
  float master_gain = 1.0F;
  bool master_muted = false;
};

struct AudioResult {
  StageStatus status = StageStatus::missing;
  AudioBlock samples;
  SampleRange range;
  StageError error = StageError::none;
};
```

音频按时间线样本区间推进（默认 20ms / 960 帧 @ 48 kHz 立体声），不携带 `FrameRef` 或图层样本。图内部统一使用 planar float32；实时预渲染末端由 `RealtimeAudioSinkStage` 转为 interleaved float32 写入无锁 SPSC 环缓，离线导出末端由 `OfflineAudioSinkStage` 提交给 `IAudioCommitter`。

### 3.4 明确否决的两种实现

- **不使用 `std::variant<VideoResult, AudioResult>` 作为统一结果**：避免视频节点感知音频并引入模式分支。
- **不复制一套 AudioDAG**：两份连接、取消、指标和增量编译实现会逐渐漂移。

## 4. 总体结构

```mermaid
graph TD
  TR[Transport<br/>epoch 唯一权威] --> EB[FlowEpochBarrier]
  PC[PlaybackClock<br/>Wall + Audio 自适应主时钟] -. 节律与早停基准 .-> VS

  subgraph PG[PlayerGraph：组合与协调根]
    EB
    VF[VideoFlow<br/>pool 线程池]
    AF[AudioFlow<br/>独立 audio_pool 线程池]
  end

  VF -->|视频帧 Token| VS[PreviewSinkStage / VideoEncodeStage]
  AF -->|样本区间 AudioRequest| AS[RealtimeAudioSink / OfflineAudioSink]
  AS --> RB[SpscAudioRingBuffer 无锁环缓]
  RB --> DEV[IAudioOutput 实时设备回调]
  DEV -. 消费帧数 + device_latency .-> PC

  VF -->|每视频轨独占| VR[视频 MediaStreamReader<br/>音频流 AVDISCARD_ALL]
  AF -->|每音频轨独占| AR[音频 MediaStreamReader<br/>视频流 AVDISCARD_ALL]

  EB -. quiesce / position / reset / resume .-> VF
  EB -. quiesce / position / reset / resume .-> AF
```

当前已装配的视频播放链（[video_flow.cpp](../src/mediaflow/editor/video_flow.cpp)）：

```text
TrackVideoPacketSource → DemuxStage(PacketPrefetcher) → VideoDecodeStage → ColorConvertStage → UploadStage → CompositorStage → PreviewSinkStage
```

> 注：当前图像色转与合成暂运行在 CPU 侧；`TransformStage`、`VideoEffectStage`、`TransitionStage` 已有独立阶段实现，待后续引入 Filament GPU 渲染链路时统一整合为 GPU Shader 流程（见 [known_issues.md](known_issues.md) `ISSUE-05`）。

当前已装配的音频链（[audio_flow.cpp](../src/mediaflow/editor/audio_flow.cpp)）：

```text
AudioTrackStage(独占音频 Reader + SoftAudioDecoder + SampleConverter) → AudioMixStage → RealtimeAudioSinkStage / OfflineAudioSinkStage
```

## 5. 独立 Reader 策略（已取代共享 SourceGate）

早期设计曾尝试用 `SourceRuntimeRegistry` + `SourceGate` 让多条轨道和音视频共享同一个 `MediaStreamReader`。实测发现，多轨画中画、不同起点/倒放区间以及音视频并行预读会频繁争抢同一容器游标并引发大量物理 seek 放大。

当前实现已改为**每条轨道独占独立 `MediaStreamReader`**：

- **视频轨**：`VideoFlow` 的每条 `TrackRuntime` 持有专属视频 `MediaStreamReader`（`subscribed_kinds = video`，容器层对音频流置 `AVDISCARD_ALL`）与 `TrackVideoPacketSource`；
- **音频轨**：`AudioFlow` 的每条 `AudioTrackStage` 持有专属音频 `MediaStreamReader`（`subscribed_kinds = audio`，容器层对视频流置 `AVDISCARD_ALL`），且支持同轨多素材自动切源，对纯视频无音轨素材合法输出等长静音；
- **线程池物理隔离**：`EditorRuntime` 为音频单独分配 `audio_pool`（`"mf-audio"`），与重算力视频软解/倒放/色转物理隔离，避免音频预渲染被视频饿死；
- **预取双重校验**：`PacketPrefetcher` 在入口和完成时均校验 `stopped / aborted / seeking / generation / epoch`，彻底避免旧事务污染缓存或析构后访问 `source`。

> 原 `SourceGate` / `SourceRuntime` 代码目前仅保留在仓库与单测中，已退出生产主链路（清理决策记录于 [known_issues.md](known_issues.md) `ISSUE-10`）。

## 6. Epoch 协调、全链路打断与安全生命周期

`Transport` 是播放会话 `epoch` 的唯一权威（放入 `PlayerSession` 以保证 `CancelView` 生命周期覆盖全部在途协程）。

Seek、Stop 或重建触发时，播放器按以下顺序推进：

1. **停设备与停泵**：停止音频硬件回调，停止视频 `TokenPump`；
2. **发布新代次并全链路主动打断**：`transport_.stop/seek` 递增 `epoch` 使旧 `CancelView` 失效；触发 `PreviewSinkStage` 唤醒与 `PlayerGraph::abort_in_flight()`（同时打断所有视频/音频 `MediaStreamReader::set_abort(true)` 与 `PacketPrefetcher::abort()`）；
3. **排空在途协程**：通过统一 RAII `InFlightGuard`（覆盖 `run_token`、`run_refresh`、`run_audio_block`）等待所有在途协程归零；运行期 Seek/Rebuild 排空超时直接返回 `ErrorCode::timeout`，绝不带病操作底层 Reader 或改图；停机拆除遇到极端驱动卡死超时时，转交独立后台回收线程等待归零后再安全拆除；
4. **`FlowEpochBarrier` 四阶段复位**：`quiesce` → `position_sources`（各轨独立定位独占 Reader）→ `reset_local`（重置预取器、音频窗与环缓）→ `resume`（解除所有轨打断状态）；
5. **重新预热并恢复**：同步预填 160ms（8 块 × 20ms）音频环缓、重锚 `PlaybackClock`、启动音频设备与视频空槽泵。

不伪造 seek epoch 的操作：

- `pause` / `resume`：不推进 epoch；暂停时按当前权威主时钟播头经 `Transport::pause_at()` 冻结；
- `set_volume` / `set_mute`、渲染参数更新（`EffectParamsVersion`）：只影响后续请求，不触发 barrier。

## 7. 音频实时约束与 AV Sync（`PlaybackClock`）

`AudioFlow` 的协程仅在 `audio_pool` 预渲染线程或离线导出线程运行。硬件设备回调（`Impl::audio_fill_callback`）只读无锁 `SpscAudioRingBuffer`（默认容量 300ms / 14400 帧）并上报消费帧数，严禁在回调内执行 DAG、FFmpeg、堆分配、加锁或日志 IO。

播放期通过统一自适应主时钟 **`PlaybackClock`**（[playback_clock.hpp](../src/mediaflow/core/runtime/playback_clock.hpp)）实现 AV Sync：

- **四态自动切换**：`wall`（无音频/纯视频）→ `audio_starting`（启动宽限 80ms 防首拍微跳）→ `audio_master`（声卡消费样本并扣除 `device_latency`，对齐蓝牙耳机等高延迟设备与声卡晶振）→ `audio_fallback`（若硬件回调停滞超过 150ms 或 `MockAudioOutput` 无回调，无缝重锚回墙钟防冻屏）；
- **统一时间基准**：视频 `PreviewSinkStage` 节律呈现、后半段过期早停、驱动线程 `skip_to` / 自然结束判定、`pause()` 冻结落点与 UI `snapshot()` 播头全部读取同一个 `PlaybackClock`；
- **片尾延迟排空**：音频预渲染抵达 `content_.duration` 后置 `audio_eos_`，硬件回调继续按拉流帧数把硬件缓冲中剩余的 `device_latency` 样本推完到扬声器出口，避免片尾提前截断。

## 8. 伴随音频、变速、静音与分段倒放

- **视频轨默认伴随音频**：草稿中的视频轨只要 `volume > 0`（未静音），会自动作为音频源参与 `AudioFlow`，天然跟随视频片段的 `speed` 与 `reversed`；独立音频轨与视频伴随音频共享 `AudioMixStage` 混音，支持 `volume`、`fade_in`、`fade_out`。
- **工作采样率**：音频引擎默认统一重采样到 `48000 Hz, 2ch`（通过 `AudioFlowConfig::output_format` 可配置；素材本身同格式时走零重采样快路径）。
- **静音保时钟**：`set_mute(true)` 不断开音频设备，由 `AudioMixStage` 输出等长全 `0.0f` 静音块，声卡晶振继续驱动 `AudioMediaClock`，取消静音时音画零跳变。
- **有界滑窗倒放（Chunked Reverse Window）**：音频倒放采用 **2 秒正向解码滑窗**（`kReverseWindowDuration = 2s`，48kHz stereo float32 约 768 KB，恒定内存 `< 2 MB`）+ **100ms AAC MDCT 预热**（`kDecoderPrerollMargin = 100ms`），支持任意时长素材流畅倒放且消除切窗/seek 爆音，不再依赖停播期全量预解大缓存。
- **变速现状**：当前变速采用线性插值重采样（变速会变调），WSOLA 等变速不变调（`TimeStretch`）作为后续增强项记录在 [known_issues.md](known_issues.md) `ISSUE-10`。

## 9. 平台边界与当前落地状态

- **Windows**：已落地可替换的 WASAPI 音频后端（[wasapi_audio_output.hpp](../src/mediaflow/platform/windows/wasapi_audio_output.hpp)）与 Win32 预览窗口/输出面（[win32_surface.hpp](../src/mediaflow/platform/windows/win32_surface.hpp)）；公共 `core/editor/pipeline` 零 Windows SDK 依赖。
- **macOS / iOS / Android**：已建立 [`platform/ios/`](../src/mediaflow/platform/ios/) 与 [`platform/android/`](../src/mediaflow/platform/android/) 目录占位，后续在相同 `IAudioOutput` / `IVideoDecoder` / `IRenderer` 契约下接入原生后端。
- **离线导出**：`AudioFlow` 已支持构造注入 `IAudioCommitter` 切换 `OfflineAudioSinkStage`，AAC-LC 编码器位于 [audio_encoder.hpp](../src/mediaflow/ffmpeg/audio_encoder.hpp)。

## 10. 相关文档

- [Flow 与图编译](flow.md)：`BasicFlow` / `BasicFlowBuilder` / `BasicFlowCompiler` 与运行期 DAG。
- [Stage 接口与执行语义](stage.md)：`BasicStage`、结果状态与多轨汇合 `join_tracks`。
- [已知问题与演进记录](known_issues.md)：P0/P1/P2 问题清单与落地状态。
