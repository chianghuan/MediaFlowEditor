# MediaFlow 视频渲染图架构（RenderPlan + FrameGraphExecutor + ClipSessionManager）

本文说明 MediaFlow 视频引擎从静态「`1 Track = 1 Chain` 持久 Stage 树」演进到「**每帧声明式微 DAG（`RenderPlan`）+ Pull-Based 协程求值器（`FrameGraphExecutor`）+ 协程治理组合子（`run_on`）+ 5 态独立解码会话池（`ClipSessionManager` + `ClipDecoder`）**」的核心设计、正交抽象边界与运行时契约。

相关文档：
- 协程与执行器基础：[coroutine_executor.md](coroutine_executor.md)
- 时间线查询与选帧：[timeline.md](timeline.md)
- 拖动式 Scrub 优化与同 GOP 续解：[scrub.md](scrub.md)
- 音频图与公共 `BasicStage` / `BasicFlow` 骨架：[stage.md](stage.md)、[flow.md](flow.md)、[audio_video_flow.md](audio_video_flow.md)

核心源码：
- [render_plan.hpp](../src/mediaflow/core/runtime/render_plan.hpp) / [render_plan.cpp](../src/mediaflow/core/runtime/render_plan.cpp)
- [frame_graph_executor.hpp](../src/mediaflow/core/runtime/frame_graph_executor.hpp) / [frame_graph_executor.cpp](../src/mediaflow/core/runtime/frame_graph_executor.cpp)
- [run_on.hpp](../src/mediaflow/core/runtime/run_on.hpp)
- [clip_session_manager.hpp](../src/mediaflow/pipeline/clip_session_manager.hpp) / [clip_session_manager.cpp](../src/mediaflow/pipeline/clip_session_manager.cpp)
- [clip_decoder.hpp](../src/mediaflow/pipeline/clip_decoder.hpp) / [clip_decoder.cpp](../src/mediaflow/pipeline/clip_decoder.cpp)
- [render_graph_evaluator.hpp](../src/mediaflow/editor/render_graph_evaluator.hpp) / [render_graph_evaluator.cpp](../src/mediaflow/editor/render_graph_evaluator.cpp)
- [video_flow.hpp](../src/mediaflow/editor/video_flow.hpp) / [video_flow.cpp](../src/mediaflow/editor/video_flow.cpp)

---

## 1. 为什么放弃静态 `1 Track = 1 Chain` Stage 树

早期视频引擎沿用了「编辑期按轨道编译持久 `Stage` 链，运行期每帧沿固定边扇出拉取」的静态图模型。在复杂非编场景下，这套模型会遭遇四个根本性结构冲突：

1. **资源生命周期与图拓扑强耦合**：20 条时间上互不重叠的轨道在编译期就会实例化 20 条持久链；即便某时刻仅 1 条轨有素材，其余轨道仍需维护链壳与空转门控。
2. **单输出口与交叠转场冲突**：`Stage` 仅支持单输出口且一条轨只能绑定一条链。同轨交叠转场（2 输入）、Luma/Mask 转场（3 输入）、多画面拼接转场（4 输入）要求每个参与片段**独立完成解码与色彩归一化**后再汇入转场算子，单链塞多帧会迫使整个管线充满分支补丁。
3. **跨轨 DAG 拓扑无法静态表达**：调节层（Adjustment Layer，拦截下方已合成结果再输出）、跨轨遮罩（Track Matte，1-to-N 扇出共享同一帧）、复合片段嵌套（Compound Clip 递归求值）的依赖边会随播放头 `pts` 动态变化。
4. **静态配置与异源同轨切换冲突**：旧 `ColorConvertStage` / `UploadStage` 在建图期绑定固定分辨率与像素格式，导致同一条轨道上前后两个不同分辨率或不同像素格式（如 `NV12` 与 `YUV422P`）的片段无法无缝切换。

因此，新架构将**帧拓扑表达（无状态纯数据）**、**协程执行治理（组合子）**与**重型解码资源生命周期（有状态会话池）**彻底正交拆离。

---

## 2. 四块正交抽象与总览

```mermaid
flowchart LR
  subgraph Control["控制面 / 每帧入口 (editor::VideoFlow::execute)"]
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
    CD["ClipDecoder (无 Stage 壳)\nrun_on + DemuxStage + FrameReorder + Scrub"]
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

早期 `BasicStage::execute()` 同时捆绑了「图节点基类继承」与「协程取消/切线程/耗时打点」两件事，导致本身没有图上游的解码器与直通 Sink 也被迫继承 `Stage` 壳。

新架构将协程执行治理抽离为独立模板组合子 `core::run_on<Result>()`（[run_on.hpp](../src/mediaflow/core/runtime/run_on.hpp)）：

1. 切线程前第 1 道硬取消门（`token.context.cancelled()` 零开销短路）；
2. `co_await schedule_on(executor)`（已在目标执行器上时零开销直通）；
3. 排队醒来后第 2 道硬取消门；
4. `PhaseTimer` 自动向 `Metrics` 采集 `WaitPhase::wall` 耗时（未挂载 `Metrics` 时零时钟开销）；
5. `co_await await_on(executor, fn())`（内部异步 IO 飘线程后自动兜底拉回目标执行器）；
6. 出站前第 3 道硬取消门（防止旧代次结果泄露）。

`BasicStage::execute()`、`FrameGraphExecutor`、`ClipDecoder::decode()` 以及 `PreviewSinkStage` / `ExportSinkStage::consume()` 全部统一复用 `run_on`。

### 2.4 抽象四：`ClipSessionManager` + `ClipDecoder` + `FrameSink`

- **`ClipDecoder`**（[clip_decoder.hpp](../src/mediaflow/pipeline/clip_decoder.hpp)）：去除 `BasicStage` 继承壳，直接组合 `hal::IVideoDecoder` + `DemuxStage` + `FrameReorderBuffer` + `ExecutionLock`，对外暴露单一入口 `decode(const VideoToken&)`（内部走 `core::run_on`）。完整保留了跨 token 解码器复用、同 GOP 免 flush 续解、倒放 GOP 回退与有界缓存、Scrub 关键帧模式与预算熔断。
- **`FrameSink` 直通消费**：`PreviewSinkStage::consume(token, upstream)` 与 `ExportSinkStage::consume(token, upstream)` 直接以 `run_on` 治理消费上游帧，无需再通过 `BasicFlowBuilder` 建立静态边。
- **`editor::VideoFlow::execute(token)`**（[video_flow.cpp](../src/mediaflow/editor/video_flow.cpp)）：不再包裹外层 `core::VideoFlow` 或 `FrameGraphExecutorStage`，直通三步完成一整帧：
  1. `build_plan_for_token(token)`
  2. `co_await core::execute_render_plan(plan, token, *evaluator_, fg_exec, runtime_.metrics)`
  3. `co_await sink_->consume(token, std::move(frame))`（或 `export_sink_->consume`）

---

## 3. 5 态解码会话池与资源治理（`ClipSessionManager`）

`ClipSessionManager`（[clip_session_manager.hpp](../src/mediaflow/pipeline/clip_session_manager.hpp)）独立于渲染拓扑，按 `ClipId` 管理所有重型解码会话（`MediaStreamReader` + `DemuxStage` + `ClipDecoder`）：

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

### 3.1 与 Olive 0.2 方案的对比及关键修复

在架构选型阶段我们调研了 Olive 0.2（`NodeTraverser` + `DecoderCache` + `dry_run_thread_`）的两阶段 Job DAG 方案，并针对其两处实际缺陷做了显式修正：

| 维度 | Olive 0.2 | MediaFlow 新架构 |
| --- | --- | --- |
| 会话主键 | 按 `(source, stream)` 索引，忽略 `Block*`；同源交叠转场会共用同一解码器导致每帧来回 seek 抖动 | **按 `ClipId` 隔离**，同源交叠转场自然拥有两个独立热会话；同源硬切无交叠时支持零重开原位 **Handoff** |
| 解码器数量上限 | 仅依赖 5s 闲置定时清理，无软上限与压力回收 | **软上限 `soft_max_decoders = 12`**；`active` 会话受 `ActiveGuard` 保护永不误杀（超限场景允许安全超发，保障交叠转场与多轨合成完整出帧），非活跃 `cooldown` / `warm_l1` 会话按「未过期优先保留、超限立刻按距播放头最远 + LRU 强收」即时释放 |
| 极速 Scrub 保护 | 持续后台预热 | 快速拖动（`keyframe_scrub_mode = true`）时自动**抑制 L1 解码器预热**，仅允许低成本 L0 探测，避免与前台拖拽争抢硬解配额 |
| 前瞻预热与冷却回收 | 10s 后台线程独立遍历 | 独立后台 `mf-prewarm` 线程异步执行（最新值合并 + 80ms 节流，绝不阻塞主线程与发帧泵）：激活 `MediaFlowPlayer` / 草稿重建时自动非阻塞预热首拍（亦提供 `player.prepare()` 供指定位置预热）；同源无交叠硬切自动跳过冗余 L1 预开直接过户；按视频轨道数比例约束纯闲置 `cooldown` 槽数，并在暂停态轻量巡检回收过期会话 |

---

## 4. 动态帧元数据与零回读 GPU 路径

为彻底消除同轨异源切换时的分辨率/像素格式冲突，解码节点不再把裸像素直接塞给固定配置的下游阶段，而是由 `RenderGraphEvaluator` 将解码帧包装为随帧流动的 `DynamicDecodedPacket`（携带本帧真实的 `width / height / PixelLayout / TextureKind / ColorInfo / rotation_cw / flip_horizontal / SAR`）：

- **GPU 零回读预览路径（Vulkan / Metal）**：当存在硬件颜色处理器（`renderer_.color_processor() != nullptr`）且为预览模式时，`ColorNormalizeOp`、`TransitionOp` 与 `CompositorOp` 全程在 GPU 纹理上执行，`PreviewSinkStage` 直接上屏呈现，零 CPU 回读。
- **全格式兼容与方向回退**：当输入为 `YUV422P` / `YUV444P`、或存在旋转/镜像/非正方形 SAR 时，自动无缝回落到 CPU SIMD/标量色彩转换与几何变换再提交渲染，对上层完全透明。

---

## 5. 与既有 `BasicStage` / `BasicFlow` 的边界

视频预览、抽帧与导出的渲染求值链路已全部迁移至本架构，并清理了旧静态视频阶段（`ColorConvertStage`、`UploadStage`、`TransformStage`、`TransitionStage`、`CompositorStage`、`VideoEffectStage`、`ImageSourceStage`、`SourcePrewarmController`、`DecodeSessionBudget`、`VideoDecodeStage` 等）。

以下模块由于拓扑天生静态、线性或音频样本拉取模型稳定，继续合理复用 `BasicStage` / `BasicFlow` / `BasicFlowCompiler`：

- 音频图：`editor::AudioFlow`（`AudioFlowCompiler`、`AudioTrackStage`、`AudioMixStage`、`AudioSinkStage`）；
- 离线导出后端封装链：`VideoEncodeStage` -> `MuxerStage`；
- 核心层通用运行时原语与基础单测（`BasicStage`、`BasicFlow`、`BasicFlowCompiler`、`TrackJoin`、`TrackFallback`、`EffectStage`）。
