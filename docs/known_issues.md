# MediaFlowEditor 项目问题总盘点与方案讨论记录

本文记录当前代码库经架构与实现审视后梳理出的问题清单，用于**逐项讨论、确定技术方案并持续更新落地状态**。

---

## 总览表

| 编号 | 优先级 | 模块 | 问题简述 | 当前状态 |
| :--- | :--- | :--- | :--- | :--- |
| `ISSUE-01` | 🔴 P0 | `editor/player` | 停机/刷新超时后强拆图与在途协程裸引用 UAF 风险 | ✅ 已解决 |
| `ISSUE-02` | 🔴 P0 | `pipeline/packet_prefetch` | 取消打断 IO 后消费端可能挂死，且 `read_once` 未先判 `stopped` | ✅ 已解决 |
| `ISSUE-03` | 🔴 P0 | `pipeline/video_decode` | 视频倒放无界帧缓存（移动端 OOM）与分层 B 帧跳包/首包 PTS 风险 | ✅ 已解决 |
| `ISSUE-04` | 🔴 P0 | `editor/player` | `AudioMediaClock` 尚未在播放期正式接管视频主时钟（AV Sync 切入点） | ✅ 已解决 |
| `ISSUE-05` | 🟡 P1 | `pipeline` / `hal` | CPU 像素链路与移动端零拷贝硬解/GPU Shader 渲染模型冲突 | 待讨论 |
| `ISSUE-06` | 🟡 P1 | `editor/video_flow` | 违背 `IGpuContext::executor()` 线程亲和契约（GLES/Metal 隐患） | 待讨论 |
| `ISSUE-07` | 🟡 P1 | `editor/video_flow` | 绕过 `BackendRegistry` 硬编码软解，且编译期同步解码首帧写死布局 | 待讨论 |
| `ISSUE-08` | 🟡 P1 | `platform/common` | `DesktopTexture` 非 standard-layout 指针强转 UB 隐患 | 待讨论 |
| `ISSUE-09` | 🟢 P2 | `editor` / `pipeline` | 视频单轨多素材切源、同轨转场/特效、异步 Scrub 与 10-bit/HDR 缺口 | 待讨论 |
| `ISSUE-10` | 🟢 P2 | `editor/audio_flow` & 历史代码 | 音频变速不变调（TimeStretch）缺失，以及废弃的 `SourceGate`/`SourceRuntime` 清理 | 待讨论 |

> **近期已解决项（存档备查）**：
> - ✅ Token 生产/消费模型反转：已改为「空槽事件驱动 + `PreviewSinkStage` 主时钟保序节律呈现 + 后半段过期早停」。
> - ✅ 音视频与多轨共享单 Reader 争抢：`VideoFlow` 与 `AudioFlow` 已改为每轨独占独立 Reader。
> - ✅ `AudioFlow`、视频轨默认伴随音频、草稿音频轨/淡入淡出及 Windows WASAPI 后端已落地并修复破音问题。
> - ✅ 暂停后 Seek 漏排空与 `driver_id_` 非原子竞态已修复。
> - ✅ 平台分目录（`platform/common`、`platform/windows`、`platform/ios`、`platform/android`、`apps/windows_preview`、`core/executor/platform`）与 `color_convert_stage.cpp` 的 ARM64/MSVC SIMD 宏错误已修复。

---

## 问题明细与讨论记录

### `ISSUE-01`（🔴 P0）：`MediaFlowPlayer` 超时强拆 UAF 风险

- **涉及文件**：[player.cpp](../src/mediaflow/editor/player.cpp)、[player.hpp](../src/mediaflow/editor/player.hpp)、[player_graph.hpp](../src/mediaflow/editor/player_graph.hpp)、[video_flow.hpp](../src/mediaflow/editor/video_flow.hpp)、[audio_flow.hpp](../src/mediaflow/editor/audio_flow.hpp)、[editor.cpp](../src/mediaflow/editor/editor.cpp)
- **问题描述**：
  1. `shutdown()` 中 `wait_active()` / `wait_audio_idle()` 最多等待 `kDrainTimeout`（2000ms），但**不检查返回值**；如果某个在途解码或 IO 任务超过 2s 未退出，代码会继续执行 `graph_.reset()` 并析构 `Impl`，而在途 `run_token` / `run_audio_block` 仍持有 `Flow&`、`Impl&` 与 `&media_clock_` 裸引用/裸指针，触发 Use-After-Free。
  2. `refresh_frame()` 派发的 `run_refresh` 协程未纳入 `active_` 计数，一旦 `refresh_frame()` 超时返回后播放器立即析构，会在 0ms 强拆并触发 UAF。
  3. `do_seek()` / `do_rebuild()` 同样丢弃排空等待的返回值，超时后继续 `sync_epoch()` 或 `graph_->compile()`，会与旧协程并发读写 FFmpeg 上下文或就地销毁 Stage。
- **方案讨论**：
  1. **统一在途计数（RAII `InFlightGuard`）**：把 `run_token`、`run_refresh`、`run_audio_block` 全部纳入同一个 RAII 在途守卫计数，彻底消灭未计数的“幽灵协程”。
  2. **全链路主动打断**：在停播/析构/Seek 排空前，依次执行停音频设备、停泵、`transport_.stop(admission_)`（递增 epoch + 触发 `CancelView`）、`PreviewSinkStage::abort()`，并新增 `PlayerGraph::abort_in_flight()` → `VideoFlow::abort_in_flight()`（打断所有轨的 `MultiStreamReader::abort_io()` 与 `DemuxStage`/预取器）与 `AudioFlow::abort_in_flight()`（打断音频 `MultiStreamReader::abort_io()`），让绝大多数卡在 IO/等待的协程在毫秒级退栈。
  3. **运行期严格判超时**：`do_seek()` / `do_rebuild()` / `do_stop()` / `do_play()` 复卷路径检查排空返回值，超时直接返回 `ErrorCode::timeout`，绝不带病操作底层 Reader 或销毁重建图。
  4. **所有权保活 + 极端卡死后台托管兜底（Reaper）**：
     - 将图与播放会话核心状态（`PlayerSession`：`graph_`、`media_clock_`、`audio_clock_`、在途计数与信号、以及对 `EditorRuntime` / `VideoSurface` / `IAudioOutput` 的保活引用）封装为 `std::shared_ptr<PlayerSession>`。
     - 所有派发出去的无主协程（`run_token`、`run_refresh`、`run_audio_block`）都按值捕获 `std::shared_ptr<PlayerSession>` 与 `InFlightGuard`，物理上杜绝任何裸引用悬垂。
     - 正常路径 `shutdown()` 在全链路打断后快速同步排空并完成析构；若遇到极端驱动/内核卡死导致排空仍超时，则不强拆、不卡死调用线程，而是将残留的 `std::shared_ptr<PlayerSession>` 移交给外部独立后台收尸线程（独立于 `ThreadPoolExecutor`，避免工作线程自 join 死锁），等在途计数真正归零后再安全执行 `on_flow_destroy()`、`graph_->shutdown()` 与释放。
- **决议与状态**：`✅ 已解决`（2026-12-10 已落地并通过全量构建与单测：新增 `EditorPlayer.DetachTimeoutReapsSafelyOnBlockedRender`、`EditorPlayer.RefreshFrameTimeoutTrackedAndReapedSafely`、`EditorPlayer.SeekAndRebuildFailWithTimeoutWhenDrainBlocked` 及 `PacketPrefetcher.AbortWakesSuspendedConsumerAndRecoversOnRestart`，全量 478 项单测与真素材套件 100% 通过）

---

### `ISSUE-02`（🔴 P0）：`PacketPrefetcher` 取消挂死与析构裸指针访问风险

- **涉及文件**：[packet_prefetch.hpp](../src/mediaflow/pipeline/packet_prefetch.hpp)、[packet_prefetch.cpp](../src/mediaflow/pipeline/packet_prefetch.cpp)、[demux_stage.hpp](../src/mediaflow/pipeline/demux_stage.hpp)、[demux_stage.cpp](../src/mediaflow/pipeline/demux_stage.cpp)、[video_decode_stage.cpp](../src/mediaflow/pipeline/video_decode_stage.cpp)
- **问题描述**：
  1. `read_once` 被源侧打断返回 `ErrorCode::cancelled` 时，刻意跳过 `waiter->complete()`，且 `set_epoch()` 不唤醒 `state_->waiter`，`next()` 也不接收 `CancelView`。若消费端此时挂在 `co_await *waiter`，在 `in_flight == 0` 下会永久挂死（真实 `TrackVideoPacketSource` 在 `context.epoch < epoch_` 时返回 `cancelled` 会直接触发）。
  2. `read_once` 入口未先加锁检查 `state->stopped` / `aborted` / `stale` 就直接解引用裸指针 `state->source->next(...)`，析构安全性过度依赖外部手动 `yield_io`，且队列中积压的旧 `generation` 任务会浪费无意义的容器读。
- **方案讨论**：
  1. **`read_once` 入口前置加锁校验**：在调用 `state->source->next(...)` 前检查 `stopped || aborted || seeking || generation != state->generation || context.epoch != state->context.epoch`；命中则直接 `--in_flight` 短路退出（不碰 `source`），若只是代次切换导致过期且存在等待者则唤醒 `waiter` 按新代次重 `arm`。
  2. **彻底修复 `cancelled` 吞 `waiter` 挂死**：
     - 旧事务（`stale`）收到 `cancelled`：依然取出并唤醒 `waiter`，让消费者醒来按新代次重 `arm` 或响应 `stopped`/`aborted`。
     - 当前代次（`!stale`）收到 `cancelled`：置一次性瞬态取消标记 `cancelled_once`（不写入永久 `state->error`）并唤醒 `waiter`，让当前挂起的 `next()` 立即返回 `ErrorCode::cancelled`，后续 `next()`/`seek()`/`restart()` 仍可正常继续。
     - `set_epoch()` 变更代次时同步取出并在锁外唤醒 `waiter`。
  3. **`next()` 支持可选 `CancelView`**：`PacketPrefetcher::next(CancelView = {})` 与 `DemuxStage::next(CancelView = {})` 在入口及唤醒循环检查 `cancel.cancelled()`，`VideoDecodeStage` 透传 `token.context.cancel`。
- **决议与状态**：`✅ 已解决`（2026-12-10 已落地并通过全量构建与单测：新增 `SourceCancelledWakesSuspendedConsumerWithoutHanging`、`SetEpochWithSourceReturningCancelledDoesNotHang`、`DestructorSkipsQueuedReadOnceWithoutTouchingSource`、`NextRespectsCancelViewImmediately` 4 项回归测试，全量 482 项单测与真素材套件 100% 通过）

---

### `ISSUE-03`（🔴 P0）：视频倒放无界内存（OOM）与分层 B 帧跳包风险

- **涉及文件**：[frame_reorder.hpp](../src/mediaflow/pipeline/frame_reorder.hpp)、[frame_reorder.cpp](../src/mediaflow/pipeline/frame_reorder.cpp)、[video_decode_stage.hpp](../src/mediaflow/pipeline/video_decode_stage.hpp)、[video_decode_stage.cpp](../src/mediaflow/pipeline/video_decode_stage.cpp)、[video_decoder.hpp](../src/mediaflow/hal/video_decoder.hpp)、[soft_video_decoder.hpp](../src/mediaflow/ffmpeg/soft_video_decoder.hpp)、[soft_video_decoder.cpp](../src/mediaflow/ffmpeg/soft_video_decoder.cpp)
- **问题描述**：
  1. `FrameReorderBuffer` 没有任何帧数或字节数上限。长 GOP 视频（如 4K 30fps、GOP=250~300）倒放时，会把整段未压缩帧全部缓存在内存（数 GB），在 iOS/Android 必然 OOM。
  2. `video_decode_stage.cpp` 倒放优化跳过 `packet.pts > source_ts` 的包，在分层 B 帧（Hierarchical B-frames）下会破坏参考链导致花屏或解码失败；同时跳包还会跳过 `++probes`，在等待迟到 B 帧时反而造成空转与误判 `missing`。
  3. 直接把段内未解码首包 PTS 记为 `segment_start_pts_` 在 Open-GOP（CRA + RADL/RASL）或含容器 Edit List 的码流上可能偏大，导致误判缺失或提前触发回退。
  4. 容器到达 `container_eof` 时未向解码器发 EOF 排空信号（`avcodec_send_packet(nullptr)`），导致含 B 帧或帧级多线程解码的片尾最后几帧滞留在解码器 DPB 中丢失。
- **方案讨论**：
  1. **有界倒放滑窗 + 超长 GOP 分段回退**：
     - 为 `FrameReorderBuffer` 增加硬预算 `Budget{max_frames = 60, max_bytes = 128 MiB}`（经 `VideoDecodeConfig::reorder_budget` 可配置），准确追踪 `cached_bytes_`；超限时淘汰缓冲头部最旧帧（至少保留 2 帧以维持安全点与候选帧），并记录 `evicted_max_pts_`。
     - 倒放期间若目标帧未命中且本段曾发生头部淘汰（且已解码推进到/越过目标或流耗尽），自动触发子窗口回退（`flush` + `reorder_.clear()` + `demux_.seek(source_ts)`），把超长 GOP 切成受预算约束的若干子窗口倒放；正常短 GOP 零额外开销。
  2. **移除有害的倒放跳包逻辑**：删除 `video_decode_stage.cpp` 中 `packet.pts > source_ts` 的 `continue` 跳包分支，保证分层 B 帧参考链完整且探测计数正常推进。
  3. **以实际解码产出的最小帧 PTS 定义 `segment_start_pts_`**：改在 `decoder_->retrieve()` 成功产出帧时以 `min(decoded_pts)` 维护 `segment_start_pts_`，天然同时兼容 Closed-GOP、Open-GOP（RADL/RASL）与 Edit List。
  4. **补齐解码器 EOF 排空（`IVideoDecoder::signal_end_of_stream()`）**：`FFmpegSoftVideoDecoder` 在待发包清空后发送 `avcodec_send_packet(nullptr)` 并由 `flush()` 复位排空态；`VideoDecodeStage` 在收到 `container_eof` 时排空所有尾帧进 `reorder_` 再 `mark_end()`。
- **决议与状态**：`✅ 已解决`（2026-12-10 已落地并通过全量构建与单测：新增 `LongGopReverseRespectsFrameBudgetAndSubGopRollbacks`、`LongGopReverseRespectsByteBudget`、`ReverseHierarchicalBFramesDoNotSkipReferencePackets`、`OpenGopLeadingRadlFramesBeforeKeyframePtsAreNotDropped`、`DrainsBufferedTailFramesOnContainerEof` 及 `SoftVideoDecoder.SignalEndOfStreamDrainsAllFramesAndFlushResets` 6 项回归测试，全量 488 项单测与真素材套件 100% 通过）

---

### `ISSUE-04`（🔴 P0）：`AudioMediaClock` 尚未在播放期正式接管视频主时钟

- **涉及文件**：[playback_clock.hpp](../src/mediaflow/core/runtime/playback_clock.hpp)、[playback_clock.cpp](../src/mediaflow/core/runtime/playback_clock.cpp)、[audio_media_clock.hpp](../src/mediaflow/core/runtime/audio_media_clock.hpp)、[audio_media_clock.cpp](../src/mediaflow/core/runtime/audio_media_clock.cpp)、[player.cpp](../src/mediaflow/editor/player.cpp)
- **问题描述**：
  - `AudioMediaClock` 虽然已接入硬件回调统计消费帧数与 `device_latency`，但 `MediaFlowPlayer` 仍将 `WallMediaClock` 注入视频流水线，导致高延迟蓝牙耳机（150~300ms）与长时播放声卡晶振漂移无法对齐。
  - 同时直接替换 `AudioMediaClock` 存在 4 个隐患：`MockAudioOutput` / 无音频场景冻屏、声卡中途断流卡死、`Transport` 墙钟与视频音频时钟分裂导致片尾提前截断或误 `skip_to`、以及流尾 `ring` 读空后 `consumed == 0` 却持续刷新 `last_callback_wall_ns_` 导致 `playhead` 卡在 `duration - device_latency`。
- **方案讨论**：
  1. **新增统一自适应主时钟 `PlaybackClock : public IMediaClock`**：组合 `WallMediaClock` + `AudioMediaClock`，实现三态无锁自动切换：
     - **Wall 模式（默认）**：无音频设备/无音轨/或 `MockAudioOutput` 未产生真实硬件回调时走墙钟；
     - **Audio Master 模式（自动接管）**：硬件回调真实消费样本（`consumed > 0` 且距上次回调 ≤ `stall_threshold` 默认 150ms）时无缝以声卡时钟为准，自动扣除 `device_latency` 与对齐晶振；静音期间因混音照常产出全 0 PCM 帧，仍保持硬件晶振锁定；
     - **断流平滑降级**：若播放中硬件回调停滞超过 `stall_threshold`，以当前已达 `playhead` 无缝重锚到墙钟继续推进（单调不倒退），恢复后可重新接管；
     - **启动缓冲防微跳**：刚 `start` 音频设备但首拍回调尚未到达的短暂窗口（默认 ≤ 80ms）内保持在锚点不提前跑偏，超时仍无回调（如 `MockAudioOutput`）自动回落墙钟。
  2. **修复片尾 `device_latency` 排空**：音频预渲染到达 `total_samples` 后置 `audio_eos_ = true`，硬件回调在流尾补静音排空硬件缓冲时按 `requested_frames` 继续推进 `AudioMediaClock`，确保高延迟设备最后 `device_latency` 的音画完整播完并精确抵达 `duration`。
  3. **统一 `MediaFlowPlayer` 时钟视图**：视频 `PreviewSinkStage`、过期早停、`tick()` 的追帧 `skip_to` 与自然结束判定、`pause()` 落点冻结及 `snapshot()` 播放态播头全部统一对齐到 `PlaybackClock`。
- **决议与状态**：`✅ 已解决`（2026-12-10 已落地并通过全量构建与单测：新增 `PlaybackClock` 自适应主时钟、`Transport::pause_at()` 与音频流尾 `device_latency` 排空；新增 `PlaybackClock` 3 项时钟状态机测试与 `AudioFlow.PlayerAudioMasterDrainsBluetoothLatencyAtEosAndKeepsClockWhileMuted` 端到端测试，全量 492 项单测与真素材套件 100% 通过）

---

### `ISSUE-05`（🟡 P1）：CPU 像素链路与移动端零拷贝硬解/GPU 渲染冲突

- **涉及文件**：[video_flow.cpp](../src/mediaflow/editor/video_flow.cpp)、[color_convert_stage.cpp](../src/mediaflow/pipeline/color_convert_stage.cpp)、[upload_stage.cpp](../src/mediaflow/pipeline/upload_stage.cpp)、[transform_stage.cpp](../src/mediaflow/pipeline/transform_stage.cpp)、[video_effect_stage.cpp](../src/mediaflow/pipeline/video_effect_stage.cpp)
- **问题描述**：
  - 当前装配链为 `SoftDecode (YUV) → CPU ColorConvert (YUV→RGBA8) → Upload → CPU Compositor`（先转 RGBA8 再上传，带宽膨胀 2.67×，且与 `docs/flow.md` 规划的 `Upload → ColorConvert` 相反）。
  - `TransformStage` / `VideoEffectStage` 等也假设 `FrameRef::payload()` 是可读 CPU 字节缓冲。这与 iOS（VideoToolbox `CVPixelBuffer` → Metal）和 Android（MediaCodec `SurfaceTexture` → GLES/Vulkan）的零拷贝 GPU Shader 渲染模型存在根本冲突。
- **方案讨论**：_待讨论_
- **决议与状态**：`待讨论`

---

### `ISSUE-06`（🟡 P1）：违背 `IGpuContext::executor()` 线程亲和契约

- **涉及文件**：[video_flow.cpp](../src/mediaflow/editor/video_flow.cpp)（`create_chain` / `create_compositor`）、[renderer.hpp](../src/mediaflow/hal/renderer.hpp)（L105-L106）
- **问题描述**：
  - `hal/renderer.hpp` 明确规定 `UploadStage` 与 `CompositorStage` 必须绑定到 `IGpuContext::executor()`，但 `VideoFlow` 当前将它们挂在了 `runtime_.render` 上。
  - 纯 CPU 渲染下不暴露，但接入 OpenGL ES（强线程绑定上下文）或平台渲染队列后会直接崩溃。
- **方案讨论**：_待讨论_
- **决议与状态**：`待讨论`

---

### `ISSUE-07`（🟡 P1）：`VideoFlow` 绕过 `BackendRegistry` 且编译期同步硬解首帧探测

- **涉及文件**：[video_flow.cpp](../src/mediaflow/editor/video_flow.cpp)（`prepare_track` / `create_chain`）、[backend_registry.hpp](../src/mediaflow/core/backend/backend_registry.hpp)
- **问题描述**：
  - `VideoFlow` 直接硬编码 `std::make_unique<ffmpeg::FFmpegSoftVideoDecoder>()`，绕过了 `BackendRegistry`（违背 `openspec/config.yaml` 平台抽象约束）。
  - `prepare_track()` 在建图期临时创建解码器同步解第一帧拿到 `YuvLayout` 再 seek 回 0，既拖慢冷启动，又把宽高与像素布局写死在编译期，导致同轨无法切换不同分辨率/像素格式的素材。
- **方案讨论**：_待讨论_
- **决议与状态**：`待讨论`

---

### `ISSUE-08`（🟡 P1）：`DesktopTexture` 非 standard-layout 指针强转 UB 隐患

- **涉及文件**：[cpu_renderer.cpp](../src/mediaflow/platform/common/cpu_renderer.cpp)（L15-L19）、[compositor_stage.cpp](../src/mediaflow/pipeline/compositor_stage.cpp)（L90）
- **问题描述**：
  - `DesktopTexture` 包含 `std::vector<std::uint8_t>` 与 `core::FrameRef`（属于非 standard-layout 类型），但上层通过 `handle.as<hal::GpuTexture>()` 直接把 `DesktopTexture*` 强转为 `hal::GpuTexture*` 访问，在 C++ 标准下属于未定义行为（UB）。
- **方案讨论**：_待讨论_
- **决议与状态**：`待讨论`

---

### `ISSUE-09`（🟢 P2）：视频核心 NLE 语义与交互缺口

- **涉及文件**：[video_flow.cpp](../src/mediaflow/editor/video_flow.cpp)、[video_decode_stage.cpp](../src/mediaflow/pipeline/video_decode_stage.cpp)、[effect_stage.cpp](../src/mediaflow/core/runtime/effect_stage.cpp)、[player.cpp](../src/mediaflow/editor/player.cpp)
- **问题描述**：
  1. **视频单轨多素材切源**：目前一轨只绑死最早片段的单个素材与固定分辨率（而 `AudioTrackStage` 已支持同轨切源）。
  2. **同轨转场重叠与特效链**：`VideoDecodeStage` / `EffectStage` 仅取 `clips.front()`，忽略 B 片段；`TransformStage` / `VideoEffectStage` / `TransitionStage` 未接入 `VideoFlow`。
  3. **Scrub 拖动预览未接入 `MediaFlowPlayer`**：`player.seek()` 为同步阻塞调用，尚未接入 `ScrubPlanner` 与 `EpochSource::advance/settle` 双层取消。
  4. **色彩元数据与 10-bit/HDR**：`VideoFlow` 硬编码 BT.709 SDR Limited 并拒绝 10-bit（iPhone 常见 HLG/Dolby Vision 无法播放）。
- **方案讨论**：_待讨论_
- **决议与状态**：`待讨论`

---

### `ISSUE-10`（🟢 P2）：音频变速不变调（TimeStretch）缺失与废弃代码清理

- **涉及文件**：[audio_flow.cpp](../src/mediaflow/editor/audio_flow.cpp)、[source_gate.hpp](../src/mediaflow/editor/source_gate.hpp)、[source_runtime.hpp](../src/mediaflow/editor/source_runtime.hpp)
- **问题描述**：
  1. 当前音频变速采用线性重采样（变速会变调），尚未接入 WSOLA 等变速不变调算法（以及“是否保持音调”的片段开关）。
  2. `VideoFlow` 和 `AudioFlow` 均已改为独立 Reader，原 `SourceGate` / `SourceRuntime` 已退出生产主链路，需决定保留作为可选工具还是彻底清理减负。
- **方案讨论**：_待讨论_
- **决议与状态**：`待讨论`
