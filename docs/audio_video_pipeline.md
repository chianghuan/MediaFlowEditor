# MediaFlow 音视频双管线架构

**已落地架构：统一基于 `core::run_on` 协程执行治理，分离音视频的 typed 执行契约，音视频与各轨道各自独占独立容器读取器。**

> **当前架构总览**：`PlayerGraph` 作为音视频双管线的统一协调根（统一 `EpochBarrier`、时钟与生命周期管理）：
> - **视频管线 `editor::VideoPipeline`**（[video_pipeline.hpp](../src/mediaflow/editor/video_pipeline.hpp)）：采用 [render_plan_architecture.md](render_plan_architecture.md) 中的 `RenderPlan + FrameGraphExecutor + ClipSessionManager + ClipDemuxer + ClipDecoder + PreviewSink / ExportSink` 架构；
> - **音频管线 `editor::AudioPipeline`**（[audio_pipeline.hpp](../src/mediaflow/editor/audio_pipeline.hpp)）：由 `AudioTrackDecoder` + `AudioMixer` + `RealtimeAudioSink / OfflineAudioSink` 经 `core::run_on` 组合执行。

> 本文同步反映当前已落地的 `VideoPipeline`、`AudioPipeline`、`PlayerGraph`、`PlaybackClock` 与 Windows WASAPI / macOS AudioQueue 音频后端实现。

## 1. 方案选择

音频和视频可以放进同一条管线，也可以由 `PlayerGraph` 统一装配两条独立管线：

| 方案 | 必要改造 | 主要问题 |
| --- | --- | --- |
| 单一 AVPipeline | 把帧 Token 泛化为时间区间请求，把视频结果泛化为通用媒体结果 | 视频算子被迫感知音频载荷；帧与样本区间、背压与 Sink 语义混杂，容易退化成大量模式分支 |
| 独立 `VideoPipeline` + `AudioPipeline`（采用） | 统一 `core::run_on` 协程治理、`TokenContext`、`ExecStatus` 与 `EpochBarrier`，分别定义音视频请求、结果和 Sink | 需在会话层协调双管线代次切换与音画时钟同步 |

这里的独立不是复制两套调度实现：执行器切换、三道硬取消门、耗时打点（`Metrics` / `PhaseTimer`）、代次协调（`EpochBarrier`）与时钟同步全部复用公共核心原语；分离的是媒体载荷、执行粒度、线程池资源与终端 Sink 语义。

## 2. `PlayerGraph` 的含义

`PlayerGraph`（[player_graph.hpp](../src/mediaflow/editor/player_graph.hpp)）表示“一次 player 会话的管线组合与控制协调根”，负责：

- 持有 `VideoPipeline` 与可选的 `AudioPipeline` 及其编译产物；
- 持有统一的 `EpochBarrier`，在每次代次突变时按固定阶段编排双管线复位；
- 透传 `compile(PlayerContent)`、`abort_in_flight(bool permanent)` 与 `shutdown()`，按轨道类型把统一 `Timeline` 分发给视频管线和音频管线。

## 3. 复用治理原语，分离 typed 契约

公共执行治理原语与结果契约：

```cpp
// core/runtime/run_on.hpp — 统一协程治理（三道硬取消门 + Executor 切换 + PhaseTimer）
template <class Result, class Request, class Fn>
Task<Result> run_on(Executor& executor, const Request& request,
                    std::string_view node_name, const Metrics* metrics, Fn&& fn);

// core/runtime/exec_result.hpp — 统一执行状态与错误码
enum class ExecStatus { ok, missing, no_material, failed, end_of_stream, end_of_file, skipped, cancelled };
enum class ExecError  { none, invalid_state, execution_failed };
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

- 协程执行治理：`core::run_on`（切线程前/醒来后/出站前三道 `CancelView` 硬取消检查 + `schedule_on`/`await_on` + `PhaseTimer` 分阶段耗时采集）；
- 统一结果契约：`ExecStatus` / `ExecError`、`PhaseSample::node`；
- 共享标识与控制原语：`TokenContext`、`TrackId`、`ClipId`、`SourceId`、`EpochBarrier`、`PlaybackClock`。

### 3.2 视频契约

`VideoToken`（[video_token.hpp](../src/mediaflow/core/runtime/video_token.hpp)）是零堆分配的纯值类型，表达一个帧时刻，包含 `TokenContext`、`timeline_ts`、`scrub`、`keyframe_only` 以及播放态迟到早停判断 `expired_for_playback()`。`VideoResult`（[video_result.hpp](../src/mediaflow/core/runtime/video_result.hpp)）只携带视频所需的 `ExecStatus`、`FrameRef` 与 `ExecError`。

视频由空槽背压驱动（`TokenAdmission` + `TokenPump`），经 `RenderPlan + FrameGraphExecutor + RenderGraphEvaluator` 求值后：预览消费端在 `PreviewSink` 按 `TokenId` 保序并由 `TimerExecutor` 对齐主时钟节律上屏；离线导出在 `ExportSink` 按序提交给 `MediaFlowExporter` 的编码/封装器。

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
  ExecStatus status = ExecStatus::missing;
  AudioBlock samples;
  SampleRange range;
  ExecError error = ExecError::none;
};
```

音频按时间线样本区间推进（默认 20ms / 960 帧 @ 48 kHz 立体声），不携带 `FrameRef` 或图层样本。管线内部统一使用 planar float32；实时预渲染末端由 `RealtimeAudioSink` 转为 interleaved float32 写入无锁 SPSC 环缓，离线导出末端由 `OfflineAudioSink` 提交给 `IAudioCommitter`。

### 3.4 明确否决的两种实现

- **不使用 `std::variant<VideoResult, AudioResult>` 作为统一结果**：避免视频算子感知音频并引入模式分支。
- **不引入继承式静态拓扑骨架**：音视频全部直接通过 `core::run_on` 组合异步执行单元，零虚函数壳与静态拓扑包袱。

## 4. 总体结构

```mermaid
graph TD
  TR[Transport<br/>epoch 唯一权威] --> EB[EpochBarrier]
  PC[PlaybackClock<br/>Wall + Audio 自适应主时钟] -. 节律与早停基准 .-> VS

  subgraph PG[PlayerGraph：组合与协调根]
    EB
    VP[VideoPipeline<br/>pool 线程池]
    AP[AudioPipeline<br/>独立 audio_pool 线程池]
  end

  VP -->|视频帧 Token| VS[PreviewSink / ExportSink]
  AP -->|样本区间 AudioRequest| AS[RealtimeAudioSink / OfflineAudioSink]
  AS --> RB[SpscAudioRingBuffer 无锁环缓]
  RB --> DEV[IAudioOutput 实时设备回调]
  DEV -. 消费帧数 + device_latency .-> PC

  VP -->|按 ClipId 独立会话| VR[视频 MediaStreamReader<br/>音频流 AVDISCARD_ALL]
  AP -->|每音频轨独占| AR[音频 MediaStreamReader<br/>视频流 AVDISCARD_ALL]

  EB -. quiesce / position / reset / resume .-> VP
  EB -. quiesce / position / reset / resume .-> AP
```

当前视频执行路径（[video_pipeline.cpp](../src/mediaflow/editor/video_pipeline.cpp)）：

```text
RenderPlan(纯数据微 DAG) → FrameGraphExecutor(协程并发拉取) → RenderGraphEvaluator(ClipSessionManager + ClipDemuxer + ClipDecoder + IRenderer) → PreviewSink / ExportSink
```

当前音频执行路径（[audio_pipeline.cpp](../src/mediaflow/editor/audio_pipeline.cpp)）：

```text
AudioTrackDecoder(独占音频 Reader + SoftAudioDecoder + SampleConverter, run_on) → AudioMixer(run_on + when_all_on) → RealtimeAudioSink / OfflineAudioSink(run_on)
```

## 5. 独立 Reader 策略

音视频及各轨道之间**不共享** `MediaStreamReader`：多轨画中画、不同起点/倒放区间以及音视频并行预读若共用同一容器游标，会频繁争抢游标并引发大量物理 seek 放大。

因此实现上采用**独立 `MediaStreamReader` 隔离**：

- **视频侧**：`VideoPipeline` 经 `ClipSessionManager` 按 `ClipId` 懒激活、预热与复用专属视频 `MediaStreamReader`（`subscribed_kinds = video`，容器层对音频流置 `AVDISCARD_ALL`）+ `ClipDemuxer` + `ClipDecoder`；
- **音频侧**：`AudioPipeline` 的每条 `AudioTrackDecoder` 持有专属音频 `MediaStreamReader`（`subscribed_kinds = audio`，容器层对视频流置 `AVDISCARD_ALL`），且支持同轨多素材自动切源，对纯视频无音轨素材合法输出等长静音；
- **线程池物理隔离**：`EditorRuntime` 为音频单独分配 `audio_pool`（`"mf-audio"`），与重算力视频软解/倒放/色转物理隔离，避免音频预渲染被视频饿死；
- **预取双重校验**：`PacketPrefetcher` 在入口和完成时均校验 `stopped / aborted / seeking / generation / epoch`，彻底避免旧事务污染缓存或析构后访问 `source`。

## 6. Epoch 协调、全链路打断与安全生命周期

`Transport` 是播放会话 `epoch` 的唯一权威（放入 `PlayerSession` 以保证 `CancelView` 生命周期覆盖全部在途协程）。

Seek、Stop 或重建触发时，播放器按以下顺序推进：

1. **停设备与停泵**：停止音频硬件回调，停止视频 `TokenPump`；
2. **发布新代次并全链路主动打断**：`transport_.stop/seek` 递增 `epoch` 使旧 `CancelView` 失效；触发 `PreviewSink` 唤醒与 `PlayerGraph::abort_in_flight()`（同时打断所有视频/音频 `MediaStreamReader::set_abort(true)` 与 `PacketPrefetcher::abort()`）；
3. **排空在途协程**：通过统一 RAII `InFlightGuard`（覆盖 `run_token`、`run_refresh`、`run_audio_block`）等待所有在途协程归零；运行期 Seek/Rebuild 排空超时直接返回 `ErrorCode::timeout`，绝不带病操作底层 Reader 或改图；停机拆除遇到极端驱动卡死超时时，转交独立后台回收线程等待归零后再安全拆除；
4. **`EpochBarrier` 四阶段复位**：`quiesce` → `position_sources`（各会话/轨道独立定位独占 Reader）→ `reset_local`（重置预取器、音频窗与环缓）→ `resume`（解除所有打断状态）；
5. **重新预热并恢复**：同步预填 160ms（8 块 × 20ms）音频环缓、重锚 `PlaybackClock`、启动音频设备与视频空槽泵。

不伪造 seek epoch 的操作：

- `pause` / `resume`：不推进 epoch；暂停时按当前权威主时钟播头经 `Transport::pause_at()` 冻结；
- `set_volume` / `set_mute`、渲染参数更新（`EffectParamsVersion`）：只影响后续请求，不触发 barrier。

## 7. 音频实时约束与 AV Sync（`PlaybackClock`）

`AudioPipeline` 的协程仅在 `audio_pool` 预渲染线程或离线导出线程运行。硬件设备回调（`Impl::audio_fill_callback`）只读无锁 `SpscAudioRingBuffer`（默认容量 300ms / 14400 帧）并上报消费帧数，严禁在回调内执行协程、FFmpeg、堆分配、加锁或日志 IO。

播放期通过统一自适应主时钟 **`PlaybackClock`**（[playback_clock.hpp](../src/mediaflow/core/runtime/playback_clock.hpp)）实现 AV Sync：

- **四态自动切换**：`wall`（无音频/纯视频）→ `audio_starting`（启动宽限 80ms 防首拍微跳）→ `audio_master`（声卡消费样本并扣除 `device_latency`，对齐蓝牙耳机等高延迟设备与声卡晶振）→ `audio_fallback`（若硬件回调停滞超过 150ms 或 `MockAudioOutput` 无回调，无缝重锚回墙钟防冻屏）；
- **统一时间基准**：视频 `PreviewSink` 节律呈现、后半段过期早停、驱动线程 `skip_to` / 自然结束判定、`pause()` 冻结落点与 UI `snapshot()` 播头全部读取同一个 `PlaybackClock`；
- **片尾延迟排空**：音频预渲染抵达 `content_.duration` 后置 `audio_eos_`，硬件回调继续按拉流帧数把硬件缓冲中剩余的 `device_latency` 样本推完到扬声器出口，避免片尾提前截断。

## 8. 伴随音频、变速、静音与分段倒放

- **视频轨默认伴随音频**：草稿中的视频轨只要 `volume > 0`（未静音），会自动作为音频源参与 `AudioPipeline`，天然跟随视频片段的 `speed` 与 `reversed`；独立音频轨与视频伴随音频共享 `AudioMixer` 混音，支持 `volume`、`fade_in`、`fade_out`。
- **工作采样率**：音频引擎默认统一重采样到 `48000 Hz, 2ch`（通过 `AudioPipelineConfig::output_format` 可配置；素材本身同格式时走零重采样快路径）。
- **静音保时钟**：`set_mute(true)` 不断开音频设备，由 `AudioMixer` 输出等长全 `0.0f` 静音块，声卡晶振继续驱动 `AudioMediaClock`，取消静音时音画零跳变。
- **有界滑窗倒放（Chunked Reverse Window）**：音频倒放采用 **2 秒正向解码滑窗**（`kReverseWindowDuration = 2s`，48kHz stereo float32 约 768 KB，恒定内存 `< 2 MB`）+ **100ms AAC MDCT 预热**（`kDecoderPrerollMargin = 100ms`），支持任意时长素材流畅倒放且消除切窗/seek 爆音，不再依赖停播期全量预解大缓存。
- **变速现状**：当前变速采用线性插值重采样（变速会变调），WSOLA 等变速不变调（`TimeStretch`）作为后续增强项记录在 [known_issues.md](known_issues.md) `ISSUE-10`。

## 9. 平台边界与当前落地状态

- **Windows**：已落地可替换的 WASAPI 音频后端（[wasapi_audio_output.hpp](../src/mediaflow/platform/windows/wasapi_audio_output.hpp)）与 Win32 预览窗口/输出面（[win32_surface.hpp](../src/mediaflow/platform/windows/win32_surface.hpp)）；公共 `core/editor/pipeline` 零 Windows SDK 依赖。
- **macOS**：已落地 CoreAudio/AudioQueue 音频后端与 AppKit/Metal 预览窗口/输出面；**iOS / Android / OHOS / Linux** 已建立目录占位，在相同 `IAudioOutput` / `IVideoDecoder` / `IRenderer` 契约下接入原生后端。
- **离线导出**：`AudioPipeline` 支持构造注入或热切换 `IAudioCommitter` 挂载 `OfflineAudioSink`，AAC-LC 编码器位于 [audio_encoder.hpp](../src/mediaflow/ffmpeg/audio_encoder.hpp)。

## 10. 相关文档

- [视频渲染图架构](render_plan_architecture.md)：`RenderPlan`、`FrameGraphExecutor`、`run_on` 与 `ClipSessionManager`。
- [离线导出架构](export.md)：共享前端、`ExportSink`、编码与 `ffmpeg::Muxer`。
- [协程与执行器](coroutine_executor.md)：`Task<T>`、`Executor` 与 `run_on` 治理模型。
- [已知问题与演进记录](known_issues.md)：P0/P1/P2 问题清单与落地状态。
