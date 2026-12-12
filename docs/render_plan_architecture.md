# MediaFlow 视频渲染图架构（RenderPlan + FrameGraphExecutor + ClipSessionManager）

本文说明 MediaFlow 视频引擎的核心架构：**每帧声明式微 DAG（`RenderPlan`）+ Pull-Based 协程求值器（`FrameGraphExecutor`）+ 协程治理组合子（`run_on`）+ 5 态独立解码会话池（`ClipSessionManager` + `ClipDecoder`）**，以及其正交抽象边界与运行时契约。

相关文档：
- 协程与执行器基础：[coroutine_executor.md](coroutine_executor.md)
- 时间线查询与选帧：[timeline.md](timeline.md)
- 拖动式 Scrub 优化与同 GOP 续解：[scrub.md](scrub.md)
- 音频管线与音视频双管线协同：[audio_video_pipeline.md](audio_video_pipeline.md)

核心源码：
- [render_plan.hpp](../src/mediaflow/core/runtime/render_plan.hpp) / [render_plan.cpp](../src/mediaflow/core/runtime/render_plan.cpp)
- [frame_graph_executor.hpp](../src/mediaflow/core/runtime/frame_graph_executor.hpp) / [frame_graph_executor.cpp](../src/mediaflow/core/runtime/frame_graph_executor.cpp)
- [run_on.hpp](../src/mediaflow/core/runtime/run_on.hpp) / [exec_result.hpp](../src/mediaflow/core/runtime/exec_result.hpp)
- [clip_session_manager.hpp](../src/mediaflow/pipeline/clip_session_manager.hpp) / [clip_session_manager.cpp](../src/mediaflow/pipeline/clip_session_manager.cpp)
- [clip_decoder.hpp](../src/mediaflow/pipeline/clip_decoder.hpp) / [clip_decoder.cpp](../src/mediaflow/pipeline/clip_decoder.cpp)
- [render_graph_evaluator.hpp](../src/mediaflow/editor/render_graph_evaluator.hpp) / [render_graph_evaluator.cpp](../src/mediaflow/editor/render_graph_evaluator.cpp)
- [video_pipeline.hpp](../src/mediaflow/editor/video_pipeline.hpp) / [video_pipeline.cpp](../src/mediaflow/editor/video_pipeline.cpp)

---

## 1. 设计动机：非编场景的四类结构性需求

复杂非编工程要求渲染拓扑本身随时间变化，这带来四个必须正面解决的结构性需求：

1. **资源生命周期与拓扑解耦**：时间上互不重叠的轨道不应在未命中时也持有常驻资源；只有当前与临近播放头的片段才需要真实解码会话。
2. **多输入算子必须一等公民化**：同轨交叠转场（2 输入）、Luma/Mask 转场（3 输入）、多画面拼接转场（4 输入）都要求每个参与片段**独立完成解码与色彩归一化**后再汇入转场算子，因此拓扑必须允许任意扇入扇出，而非固定单输出口。
3. **跨轨依赖边随播放头动态变化**：调节层（Adjustment Layer，拦截下方已合成结果再输出）、跨轨遮罩（Track Matte，1-to-N 扇出共享同一帧）、复合片段嵌套（Compound Clip 递归求值）的依赖关系只在给定 `pts` 上成立。
4. **异源同轨无缝切换**：同一条轨道相邻片段可能分辨率、像素格式（如 `NV12` 与 `YUV422P`）与朝向都不同，管线不能在构建期绑定固定分辨率与像素格式。

为此，架构将**帧拓扑表达（无状态纯数据）**、**协程执行治理（组合子）**与**重型解码资源生命周期（有状态会话池）**彻底正交拆离。

---

## 2. 四块正交抽象与总览

```mermaid
flowchart LR
  subgraph Control["控制面 / 每帧入口 (editor::VideoPipeline::execute)"]
    direction LR
    T["VideoToken (timeline_ts, epoch, cancel)"]
    RP["1. CachedRenderPlanBuilder\n纯数据微 DAG (RenderPlan)"]
    FG["2. execute_render_plan()\nPull-Based 协程求值器\nO(1) NodeEvalSlot 帧内共享"]
    SK["3. FrameSink::consume()\nPreviewSink / ExportSink\n(受 run_on 治理)"]
    T --> RP --> FG --> SK
  end

  subgraph Backend["有状态执行后端 (RenderGraphEvaluator)"]
    direction TB
    CSM["ClipSessionManager (5 态)\ncold / warm_l0 / warm_l1 / active / cooldown\n按 ClipId 隔离 · 软上限 12 · LRU+TTL"]
    CD["ClipDecoder\nrun_on + ClipDemuxer + FrameReorder + Scrub"]
    GPU["GPU / CPU 算子\nColorNormalize / Effect / Transition / Compositor"]
    CSM --> CD
  end

  FG -->|"ClipDecodeOp → clip strand"| CSM
  FG -->|"Color/Transition/Compositor → GPU/render strand"| GPU
```

### 2.1 抽象一：`RenderPlan` / `RenderOp`（纯数据微 DAG）

`RenderPlan`（[render_plan.hpp](../src/mediaflow/core/runtime/render_plan.hpp)）是**零资源、零线程、可拷贝、可哈希、可打印**的纯值类型：

- 节点由紧凑数组 `std::vector<RenderNode>` 存储，`NodeId` 即数组下标（`O(1)` 索引）；
- 节点间依赖通过 `PortRef{NodeId node, std::uint8_t port}` 显式连接，天然支持**多输出口（Multi-Outlet）**与**任意 1-to-N 扇出**；
- 算子集合 `RenderOp` 为闭合 `std::variant`：
  - `ClipDecodeOp`：单个视频片段在指定 `source_ts` 的解码求值；
  - `ImageLoadOp`：静态图片源加载；
  - `ColorNormalizeOp`：解码包上传/色彩矩阵转换/方向与 SAR 校正（每帧读取动态 `FrameMeta`，不再依赖建图期配置）；
  - `EffectOp`：片段级或调节层效果；
  - `TransitionOp`：2/3/4 任意多输入交叠转场（每个输入已各自独立完成 `ColorNormalizeOp`）；
  - `MatteApplyOp`：跨轨遮罩合成（遮罩源作为独立上游子图被 1-to-N 扇出共享）；
  - `CompositorOp`：多图层最终合成（按图层顺序混合）。
- **区间模板缓存（`CachedRenderPlanBuilder`）**：在相邻两个切点/转场边界之间的整个连续时间段内，微 DAG 拓扑完全稳定。`CachedRenderPlanBuilder` 按 `[valid_start, valid_end)` 缓存拓扑模板，同一区间内仅更新各节点的动态 `source_ts` 与 `transition.progress`，免去每帧重复扫描时间线。
- **Dry-Run 目标提取（`extract_decode_targets()`）**：在任意未来采样点构造纯数据 `RenderPlan`，零副作用提取出未来窗口内需要的 `ClipId / SourceId / source_ts` 集合，直接驱动前瞻预热。

### 2.2 抽象二：`FrameGraphExecutor`（Pull-Based 协程求值器）

`execute_render_plan()`（[frame_graph_executor.hpp](../src/mediaflow/core/runtime/frame_graph_executor.hpp)）负责把纯数据 `RenderPlan` 落到真实多执行器协程并发执行：

- **帧内 `O(1)` 共享槽（`std::vector<NodeEvalSlot>`）**：当多个下游节点（如主画面与遮罩源、或 3 输入转场与画中画）并发拉取同一个 `NodeId` 时，首达协程将槽位状态置为 `running` 并执行一次算子，其余协程挂起在该槽位等待列表上；完成后所有等待者以引用计数零拷贝共享同一份 `NodeOutputs::ports[port]`，彻底杜绝重复解码与重复渲染。
- **跨执行器调度**：每个节点通过 `IRenderNodeEvaluator::executor_for(node)` 声明归属执行器（`ClipDecodeOp` 走该片段专属 `decode strand`，GPU 算子走 `mf-vk-gpu` 或 Metal 渲染执行器），由 `run_on` 自动完成切线程与恢复兜底。
- **帧末自动归零**：单帧求值返回后，局部帧内共享槽整体析构，所有中间 `FrameRef` 引用计数自动归零并还回缓冲池，零残留内存。

### 2.3 抽象三：`run_on` 协程治理组合子

协程执行治理被抽离为独立模板组合子 `core::run_on<Result>()`（[run_on.hpp](../src/mediaflow/core/runtime/run_on.hpp)），与「节点归属」彻底分离：本身没有上游的解码器与直通 Sink 直接调用它即可，无需任何基类继承。

它统一提供六道保障：

1. 切线程前第 1 道硬取消门（`token.context.cancelled()` 零开销短路）；
2. `co_await schedule_on(executor)`（已在目标执行器上时零开销直通）；
3. 排队醒来后第 2 道硬取消门；
4. `PhaseTimer` 自动向 `Metrics` 采集 `WaitPhase::wall` 耗时（未挂载 `Metrics` 时零时钟开销）；
5. `co_await await_on(executor, fn())`（内部异步 IO 飘线程后自动兜底拉回目标执行器）；
6. 出站前第 3 道硬取消门（防止旧代次结果泄露）。

`FrameGraphExecutor`、`ClipDecoder::decode()`、`PreviewSink::consume()`、`ExportSink::consume()` 以及音频侧的 `AudioTrackDecoder`、`AudioMixer`、`RealtimeAudioSink` / `OfflineAudioSink` 全部统一复用 `run_on`。

### 2.4 抽象四：`ClipSessionManager` + `ClipDecoder` + `FrameSink`

- **`ClipDecoder`**（[clip_decoder.hpp](../src/mediaflow/pipeline/clip_decoder.hpp)）：直接组合 `hal::IVideoDecoder` + `ClipDemuxer` + `FrameReorderBuffer` + `ExecutionLock`，对外暴露 `decode(const VideoToken&, std::optional<ClipRequest>)`（内部走 `core::run_on`）。完整保留了跨 token 解码器复用、同 GOP 免 flush 续解、倒放 GOP 回退与有界缓存、Scrub 关键帧模式与预算熔断。
- **`FrameSink` 直通消费**：`PreviewSink::consume(token, upstream)` 与 `ExportSink::consume(token, upstream)` 直接以 `run_on` 治理消费上游帧，零静态图边开销。
- **`editor::VideoPipeline::execute(token)`**（[video_pipeline.cpp](../src/mediaflow/editor/video_pipeline.cpp)）：直通三步完成一整帧：
  1. `build_plan_for_token(token)`
  2. `co_await core::execute_render_plan(plan, token, *evaluator_, fg_exec, runtime_.metrics)`
  3. `co_await sink_->consume(token, std::move(frame))`（或 `export_sink_->consume`）

---

## 3. 5 态解码会话池与资源治理（`ClipSessionManager`）

`ClipSessionManager`（[clip_session_manager.hpp](../src/mediaflow/pipeline/clip_session_manager.hpp)）独立于渲染拓扑，按 `ClipId` 管理所有重型解码会话（`MediaStreamReader` + `ClipDemuxer` + `ClipDecoder`）：

```mermaid
stateDiagram-v2
  [*] --> cold : 初始 / 已被回收
  cold --> warm_l0 : Dry-Run 命中远窗 (仅开容器 + 读索引)
  warm_l0 --> warm_l1 : 进入近窗 (配置热解码器)
  cold --> active : 本帧直接拉取 (冷启动同步提升)
  warm_l0 --> active : 本帧拉取 (升级配置解码器)
  warm_l1 --> active : 本帧拉取 (零冷启直接命中)
  active --> cooldown : ActiveGuard 释放 (保留热会话)
  cooldown --> active : 下一帧继续命中 / 同源硬切原地 Handoff
  cooldown --> cold : TTL 到期 / 超软上限 LRU 强收
  warm_l1 --> cold : 移出预热窗 / 超软上限淘汰
  warm_l0 --> cold : 移出预热窗 / 显式清理
```

### 3.1 会话池关键设计参数

| 维度 | 设计 |
| --- | --- |
| 会话主键 | **按 `ClipId` 隔离**，同源交叠转场自然拥有两个独立热会话；同源硬切无交叠时支持零重开原位 **Handoff** |
| 解码器数量上限 | **软上限 `soft_max_decoders = 12`**；`active` 会话受 `ActiveGuard` 保护永不误杀（超限场景允许安全超发，保障交叠转场与多轨合成完整出帧），非活跃 `cooldown` / `warm_l1` 会话按「未过期优先保留、超限立刻按距播放头最远 + LRU 强收」即时释放 |
| 极速 Scrub 保护 | 快速拖动（`keyframe_scrub_mode = true`）时自动**抑制 L1 解码器预热**，仅允许低成本 L0 探测，避免与前台拖拽争抢硬解配额 |
| 前瞻预热与冷却回收 | 独立后台 `mf-prewarm` 线程异步执行（最新值合并 + 80ms 节流，绝不阻塞主线程与发帧泵）：激活 `MediaFlowPlayer` / 草稿重建时自动非阻塞预热首拍（亦提供 `player.prepare()` 供指定位置预热）；同源无交叠硬切自动跳过冗余 L1 预开直接过户；按视频轨道数比例约束纯闲置 `cooldown` 槽数，并在暂停态轻量巡检回收过期会话 |

---

## 4. 动态帧元数据与零回读 GPU 路径

为彻底消除同轨异源切换时的分辨率/像素格式冲突，解码节点不再把裸像素直接塞给固定配置的下游阶段，而是由 `RenderGraphEvaluator` 将解码帧包装为随帧流动的 `DynamicDecodedPacket`（携带本帧真实的 `width / height / PixelLayout / TextureKind / ColorInfo / rotation_cw / flip_horizontal / SAR`）：

- **GPU 零回读预览路径（Vulkan / Metal）**：当存在硬件色彩转换渲染器（`renderer_.color_convert_renderer() != nullptr`）且为预览模式时，`ColorNormalizeOp`、`TransitionOp` 与 `CompositorOp` 全程在 GPU 纹理上执行，`PreviewSink` 直接上屏呈现，零 CPU 回读。
- **全格式兼容与方向回退**：当输入为 `YUV422P` / `YUV444P`、或存在旋转/镜像/非正方形 SAR 时，自动无缝回落到 CPU SIMD/标量色彩转换与几何变换再提交渲染，对上层完全透明。

---

## 5. 全链路组件构成与执行契约

- **视频管线**（`editor::VideoPipeline`）：`RenderPlan + FrameGraphExecutor + ClipSessionManager + ClipDemuxer + ClipDecoder + PreviewSink / ExportSink`；
- **音频管线**（`editor::AudioPipeline`）：`AudioTrackDecoder + AudioMixer + RealtimeAudioSink / OfflineAudioSink`（全部统一经 `core::run_on` 执行治理，详见 [audio_video_pipeline.md](audio_video_pipeline.md)）；
- **执行状态契约**：统一使用 [exec_result.hpp](../src/mediaflow/core/runtime/exec_result.hpp) 中的 `ExecStatus` / `ExecError` 与 `PhaseSample::node`。
