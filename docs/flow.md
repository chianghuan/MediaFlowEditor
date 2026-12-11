# MediaFlow Flow、FlowBuilder 与 FlowCompiler

本文说明运行时持久图的三层对象：`Flow`、`FlowBuilder`、`FlowCompiler`，以及它们的职责边界、增量重建规则和设计意图。协程与执行器语义请先阅读 [coroutine_executor.md](coroutine_executor.md)；阶段接口见 [stage.md](stage.md)；时间线查询与时间映射见 [timeline.md](timeline.md)；拖动式 seek 的取消与解码策略见 [scrub.md](scrub.md)；音视频双图目标架构见 [audio_video_flow.md](audio_video_flow.md)。

源码（均为核心层头文件模板，并由类型化别名实例化）：

- [flow.hpp](../src/mediaflow/core/runtime/flow.hpp) / [video_flow.hpp](../src/mediaflow/core/runtime/video_flow.hpp) / [audio_flow.hpp](../src/mediaflow/core/runtime/audio_flow.hpp)
- [flow_builder.hpp](../src/mediaflow/core/runtime/flow_builder.hpp)
- [flow_compiler.hpp](../src/mediaflow/core/runtime/flow_compiler.hpp)
- [stage.hpp](../src/mediaflow/core/runtime/stage.hpp) / [video_stage.hpp](../src/mediaflow/core/runtime/video_stage.hpp) / [audio_stage.hpp](../src/mediaflow/core/runtime/audio_stage.hpp)

> **架构演进说明**：视频渲染管线已全面迁移至每帧声明式微 DAG（`RenderPlan` + `FrameGraphExecutor` + `ClipSessionManager`），`editor::VideoFlow::execute()` 直接串联 `RenderPlan -> execute_render_plan() -> FrameSink::consume()`，不再通过 `BasicFlowCompiler` 为视频按轨编译静态持久链；详情请阅读 [render_plan_architecture.md](render_plan_architecture.md)。本文所述的 `BasicFlow` / `BasicFlowBuilder` / `BasicFlowCompiler` 当前主要服务于 `AudioFlow` 以及静态 DAG 核心运行时契约。

> 注：原非模板 `Flow` / `FlowBuilder` / `FlowCompiler` / `Stage` 已重构为模板骨架 `BasicFlow<TokenT, Result>`、`BasicFlowBuilder`、`BasicFlowCompiler`、`BasicStage`，并对外提供视频别名 `VideoFlow` / `VideoFlowBuilder` / `VideoFlowCompiler` / `VideoStage` 与音频别名 `AudioFlowGraph` / `AudioFlowBuilder` / `AudioFlowCompiler` / `AudioStage`。下文中为简洁起见统称 `Flow` / `FlowBuilder` / `FlowCompiler` / `Stage`。

## 1. 定位与职责边界

| 对象 | 生命周期 | 职责 |
| --- | --- | --- |
| `Flow` | 持久，跨 token、跨编辑复用 | 拥有阶段实例与连接关系，从唯一输出阶段拉取结果 |
| `FlowBuilder` | 编辑期临时对象 | 创建阶段、连接阶段、设置输出，并校验后移交给 `Flow` |
| `FlowCompiler` | 与播放/导出会话同寿命 | 把 `Timeline` 的结构编译成「每轨一条链 -> 合成阶段」的持久拓扑，并在编辑后增量重建 |

三个对象共同遵守一条边界：**结构在编辑期确定，每 token 的动态解析不经过它们**。token 到达某个轨道链后，由该链内的 Source 阶段查询 `Timeline`、调用 `warp()` 并选帧（见 [timeline.md](timeline.md)）。`FlowCompiler` 只决定「有哪些轨道、每条轨道末端接哪里」，不决定某一时刻播哪个片段。

这样划分的原因是避免每帧建图：阶段对象、解码会话、线程归属都随 `Flow` 持久存活；编辑只改变少数轨道链。

## 2. 模块与拓扑

```mermaid
graph LR
  subgraph Edit["编辑期 / 结构变化时"]
    TL[Timeline] --> FC[FlowCompiler]
    FC -->|调用工厂| FB[FlowBuilder]
    FB -->|build| FL[Flow]
  end
  subgraph Runtime["运行期 / 每个 token"]
    FL --> OUT[输出 Stage]
    OUT -->|execute_input| C1[轨道 0 链末端]
    OUT -->|execute_input| C2[轨道 1 链末端]
    OUT -->|execute_input| C3[轨道 2 链末端]
  end
```

`FlowCompiler` 产出的典型拓扑：

```text
Timeline.track 0  ->  [链内阶段 ...] -> 链末端 0  --+
Timeline.track 1  ->  [链内阶段 ...] -> 链末端 1  --+--> [Compositor]（唯一输出）
Timeline.track 2  ->  [链内阶段 ...] -> 链末端 2  --+
```

- 轨道集合来自时间线上**全部片段涉及过的轨道**，不是某一时刻的活动轨道。一个只在后半段出现片段的轨道也会拥有持久链。
- 轨道按 `TrackId` 升序连接，这个顺序就是合成阶段 `inputs()` 的顺序。
- 合成阶段是唯一输出汇点；空时间线也保留它，因此输出地址稳定。
- 链内节点由工厂注入，本层不依赖具体解码、色彩或合成实现。

### 2.1 运行期 DAG（实现状态一览）

下图展示了当前已实现的运行时与媒体阶段以及仍待集成/规划的节点。绿色实线为已实现且已接入主链路，蓝色实线为已独立实现但尚未装配进 `VideoFlow`，黄色虚线为规划中；播放与导出是两张独立编译的 `Flow` 实例，共用节点只表示复用同一套 Stage 实现。

```mermaid
graph LR
  TP[TokenPump + TokenAdmission<br/>空槽背压驱动]

  subgraph VideoTrack["每条视频轨道：一条持久链（每轨独占 Reader）"]
    direction LR
    DM[DemuxStage + PacketPrefetcher<br/>已实现] --> VD[VideoDecodeStage + FrameReorder<br/>已实现]
    VD --> CC[ColorConvertStage<br/>已实现 · 当前在 CPU]
    CC --> UP[UploadStage<br/>已实现]
    UP -. 独立已实现/待接入 .-> TF[TransformStage]
    TF -. 独立已实现/待接入 .-> FX[VideoEffectStage]
    FX -. 独立已实现/待接入 .-> TR[TransitionStage]
  end

  subgraph VideoGraph["视频合成与汇点"]
    CP[CompositorStage<br/>已实现，继承 EffectStage]
    PS[PreviewSinkStage<br/>已实现 · 主时钟保序呈现]
    VE[VideoEncodeStage<br/>已实现]
    MX[MuxerStage<br/>已实现]
  end

  UP --> CP
  CP -. 播放 Flow .-> PS
  CP -. 导出 Flow .-> VE
  VE --> MX
  TP -. token / 槽位 .-> PS
  TP -. token / 槽位 .-> VE

  subgraph AudioGraph["音频：独立 AudioFlow（每轨独占 Reader）"]
    direction LR
    AT[AudioTrackStage<br/>Reader + Decode + Convert<br/>已实现] -. 规划 .-> TS[TimeStretchStage<br/>变速不变调]
    AT --> AM[AudioMixStage<br/>已实现]
    AM -. 实时预渲染 .-> AO[RealtimeAudioSinkStage<br/>已实现]
    AM -. 离线样本 .-> AES[OfflineAudioSinkStage<br/>已实现]
    AO --> RB[SpscAudioRingBuffer<br/>已实现]
    RB --> OUT[IAudioOutput<br/>Windows WASAPI 已实现]
  end

  classDef done fill:#e8f5e9,stroke:#2e7d32,color:#1b5e20;
  classDef standalone fill:#e3f2fd,stroke:#1565c0,color:#0d47a1;
  classDef planned fill:#fff8e1,stroke:#b26a00,stroke-dasharray:5 3,color:#5d4037;
  class TP,DM,VD,CC,UP,CP,PS,VE,MX,AT,AM,AO,AES,RB,OUT done;
  class TF,FX,TR standalone;
  class TS planned;
```

阅读这张图时注意：

- 箭头从左到右表示**逻辑数据/阶段关系**；实际执行仍然是汇点向上游拉取（`PreviewSinkStage` 拉 `CompositorStage`，合成器通过 `join_tracks()` 并行拉各轨道链）。
- 当前视频播放链（[video_flow.cpp](../src/mediaflow/editor/video_flow.cpp)）暂运行在 CPU 侧，顺序为 `VideoDecode → ColorConvert(YUV→RGBA8) → Upload → Compositor → PreviewSink`；未来引入 **Filament** 跨平台 GPU/GL 渲染后将统一调整为 GPU Shader 零拷贝链路，并接入 `TransformStage` / `VideoEffectStage` / `TransitionStage`（见 [known_issues.md](known_issues.md) `ISSUE-05`）。
- 播放与导出分别编译：播放视频 Flow 的汇点是 `PreviewSinkStage`，导出视频 Flow 的汇点是 `VideoEncodeStage`；两者不会在同一 `Flow` 里同时作为输出。
- 音频采用独立 `AudioFlow`（运行在专属 `audio_pool` 线程池），与视频复用类型化 DAG 骨架；每条视频轨与每条音频轨各自独占独立 `MediaStreamReader`，不再经共享 `SourceGate` 争抢游标。详见 [音视频双图架构](audio_video_flow.md)。
- 链内节点顺序由 `TrackChainFactory` / `CompositorFactory` / `SinkFactory` 决定，不由 `BasicFlowCompiler` 硬编码。

### 2.2 音视频双图架构（已落地）

公共 `BasicStage<TokenT, Result>`、`BasicFlow<TokenT, Result>`、Builder 与 Compiler 复用 DAG、调度、取消、指标和增量编译；`VideoToken/VideoResult` 与 `AudioRequest/AudioResult` 分别表达帧和样本区间，不使用统一 variant，也不复制两套 DAG。

`PlayerGraph` 是一次 player 会话的组合与协调根，持有 `VideoFlow`、`AudioFlow` 和 `FlowEpochBarrier`；每条视频轨与音频轨各自持有独立 `MediaStreamReader`；播放期由统一自适应主时钟 `PlaybackClock`（`WallMediaClock` + `AudioMediaClock`）驱动音画同步。音频倒放采用 2 秒有界正向滑窗（恒定内存 `< 2 MB`）。完整架构见 [音视频双图架构](audio_video_flow.md)。

## 3. `Flow` 接口

| 接口 | 含义 |
| --- | --- |
| `Task<Result> execute(const TokenT&)` | 从 `output()` 开始拉取整个图；没有输出时返回 `failed(invalid_flow)` |
| `void set_metrics(const Metrics*)` | 向图内全部阶段透传可观测性采集器，自动记录 `wall` / `upstream` 耗时 |
| `FlowError validate() const` | 检查输出存在且被本 Flow 拥有；不检查可达性与环 |
| `void remove_stage(Stage&)` | 断开该阶段作为上游的全部连接、清空其所有权；若它是输出则清空输出 |
| `FlowError set_inputs(Stage&, const std::vector<Stage*>&)` | 直接重设下游的上游集合，顺序即拉取顺序；用于增量重连 |
| `stages()` / `stage_count()` / `empty()` | 只读访问拥有的阶段 |
| `output()` | 当前输出阶段，可能为 `nullptr` |
| 移动构造 / 移动赋值 | 转移阶段所有权；阶段对象位于堆上，地址不变 |

### 3.1 执行语义

`Flow::execute()` 是协程，函数体不会在调用点立即运行，而是由驱动力（`sync_wait`、`dispatch_on`、`TokenPump` 的下游接收者等）等待时启动。启动后它只做一件事：

```cpp
if (output_ == nullptr) {
  co_return StageResult::failed(StageError::invalid_flow);
}
co_return co_await output_->execute(token);
```

控制流沿 `execute_input()` 向下游到上游回溯，数据沿协程返回值向上游向下游返回。不存在节点级输入队列。

`Flow` 不加锁。按照槽位背压模型，同一张图可以同时有多个 token 在途，各阶段的协程会交错推进。因此：

- 阶段跨 token 共享的可变状态必须由执行器隔离（通常是 `SerialExecutor`）或放入 token 局部数据；
- `Flow` 只保证结构在编译完成后不再变化，不保证运行期对阶段的并发访问安全。

编辑（重编译）与 token 执行不应并发进行；应先把在途 token 排空，或在会话层保证不交叉。

### 3.2 校验与错误

| `FlowError` | 触发点 | 含义 |
| --- | --- | --- |
| `none` | — | 无错误 |
| `unknown_stage` | `connect`、`set_inputs`、`set_output`、`validate` | 阶段不是本 Flow 拥有的对象（或为空指针） |
| `duplicate_input` | `connect`、`set_inputs` | 同一上游被重复连接到同一下游 |
| `cycle` | `connect`、`set_inputs` | 新连接会形成环 |
| `no_output` | `build` / `validate` | 尚未设置输出 |

`validate()` 刻意只做浅检查：它无法高效判断「所有阶段都从输出可达」，也不重新做环检测。环和重复输入在每次 `connect`、`set_inputs` 时增量拒绝，因此只要外部只通过这两个入口改图，结构始终合法。未被输出可达的阶段仍被 `Flow` 拥有，但不会在 `execute()` 中被拉到。

## 4. `FlowBuilder` 接口

| 接口 | 含义 |
| --- | --- |
| `FlowBuilder()` / `FlowBuilder(Flow)` | 新建空图，或接管既有图做增量编辑 |
| `template <class StageType, class... Args> StageType& add_stage(Args&&...)` | 创建阶段并移交所有权，返回稳定引用 |
| `FlowError connect(Stage& upstream, Stage& downstream)` | 表示 `downstream` 拉取 `upstream`；按调用顺序保存多输入 |
| `FlowError set_output(Stage&)` | 设置唯一输出 |
| `FlowBuildResult build()` | 校验并移出 `Flow`；Builder 之后可继续构建另一张图 |
| `Flow& flow()` | 编辑期访问，用于移除阶段、重设连接、读取已建阶段 |

关键语义：

- `connect` 只追加连接，不替换；重复连接返回 `duplicate_input`。
- 多输入阶段的上游顺序等于 `connect` 的调用顺序，也就是后续 `inputs()` 的下标顺序。若有汇合语义，该顺序就是结果顺序的依据；真正的渲染顺序仍由合成阶段按 `(layer, track, clip_id)` 决定。
- `add_stage` 返回的引用在后续 `add_stage`、`connect`、`flow()` 编辑和 `Flow` 移动后都保持有效，因为阶段由 `std::unique_ptr` 单独持有。
- `build()` 无论成功与否都会移出内部 `Flow`；`FlowBuildResult::error` 为 `no_output` 时仍会得到一个没有输出的 `Flow`，对它执行会返回 `failed(invalid_flow)`。

典型用法：

```cpp
FlowBuilder builder;
auto& source = builder.add_stage<SourceStage>("source", source_strand, timeline);
auto& sink = builder.add_stage<SinkStage>("sink", sink_strand);
builder.connect(source, sink);
builder.set_output(sink);

FlowBuildResult built = builder.build();
if (!built.ok()) {
  // 处理 no_output / unknown_stage 等错误
}
```

## 5. `FlowCompiler` 接口

### 5.1 工厂契约

| 工厂 | 签名 | 契约 |
| --- | --- | --- |
| `TrackChainFactory` | `Stage*(Builder&, TrackId)` | 必须把新建阶段加入 builder，并返回链末端阶段；返回 `nullptr` 表示失败 |
| `CompositorFactory` | `Stage*(Builder&, const std::vector<TrackId>&)` | 接收按升序排列的轨道列表，其顺序即连接顺序；返回 `nullptr` 表示失败 |
| `SinkFactory`（可选） | `Stage*(Builder&, Stage& compositor)` | 在合成阶段下游挂载唯一输出汇点（如 `PreviewSinkStage` / `RealtimeAudioSinkStage`）；仅创建一次，未提供时合成阶段即为整图输出 |

工厂负责节点组成（Demux、Decode、Color、TrackOut 等），`FlowCompiler` 只负责拓扑。工厂创建的全部阶段必须通过传入的 builder 加入图，编译器据此记录「本链拥有哪些阶段」，以便轨道删除时整体回收。

### 5.2 `compile()` 的执行步骤

```mermaid
flowchart TD
  A[收集 Timeline 全部片段涉及轨道<br/>排序去重] --> B[从编译器移出既有 Flow<br/>装入 FlowBuilder]
  B --> C[删除已不存在轨道的链<br/>逐个 remove_stage]
  C --> D[按 TrackId 升序遍历]
  D --> E{既有链?}
  E -->|是| F[复用链末端与阶段实例]
  E -->|否| G[调用 TrackChainFactory]
  G --> H{成功?}
  H -->|否| I[回收本次新增阶段<br/>记录 unknown_stage]
  H -->|是| J[记录新链]
  F --> D
  J --> D
  D -->|遍历完| K{首次构建且无错误?}
  K -->|是| L[调用 CompositorFactory]
  K -->|否| M[保留既有合成阶段]
  L --> N[按轨道升序 set_inputs 合成阶段]
  M --> N
  N --> O[set_output 合成阶段<br/>build 并保存 Flow]
```

### 5.3 `FlowUpdateResult`

| 字段 | 含义 |
| --- | --- |
| `error` | 本次编译错误；`none` 表示成功 |
| `tracks` | 重建后的轨道，按 `TrackId` 升序 |
| `reused_tracks` | 沿用既有链的轨道数 |
| `created_tracks` | 新建链的轨道数 |
| `removed_tracks` | 移除链的轨道数 |
| `compositor` | 合成阶段；首次构建失败时为 `nullptr` |
| `sink` | 汇点阶段；未提供 `SinkFactory` 或首次构建失败时为 `nullptr` |

`ok()` 等价于 `error == FlowError::none`。

### 5.4 增量重建语义

- **轨道集合不变**：不调用任何工厂，阶段实例、连接和指针全部保留；仅重新 `set_inputs` 合成阶段（幂等）。
- **新增轨道**：只为新增轨道调用 `TrackChainFactory`；既有链实例不变。
- **删除轨道**：只移除该链创建的全部阶段，并从其他阶段的输入列表中摘除；其余链与合成阶段复用。
- **轨道顺序变化**：输入顺序始终按 `TrackId` 升序重设，结果顺序稳定。
- **空时间线**：轨道列表为空，仍创建（或复用）合成阶段并设为输出；`Flow` 只有一个阶段。
- **工厂失败**：本次新工厂已加入的阶段会被回滚，`error = unknown_stage`；后续新轨道不再创建，但既有链仍尽量复用。编译器保留已有阶段，但图不保证可用；修正输入后可再次 `compile()`。
- **合成阶段只在首次成功构建时创建**：之后即使轨道集合变化也复用同一实例，因此输出地址稳定。

`compile()` 不是在每帧调用的。调用时机是：时间线就绪、开始播放/导出，以及片段或轨道结构发生变化时。

## 6. 执行时序

```mermaid
sequenceDiagram
  participant D as Driver
  participant F as Flow
  participant S as 输出 Stage
  participant U as 上游 Stage
  D->>F: execute(token)
  activate F
  F->>S: output()->execute(token)
  activate S
  Note over S: schedule_on(executor_)
  S->>S: on_execute(token)
  S->>U: execute_input(0, token)
  activate U
  Note over U: 上游自行切到所属执行器
  U-->>S: StageResult
  deactivate U
  Note over S: await_on 保证回到本阶段执行器
  S-->>F: StageResult
  deactivate S
  F-->>D: StageResult
  deactivate F
```

多个上游的拉取可以由输出阶段并行发起（`when_all_on`）或顺序发起；`Flow` 本身不规定策略，只提供拓扑。

## 7. 设计考量与意图

### 7.1 为什么图是持久的

解码器、色彩转换器、线程归属和平台会话都是昂贵且稀缺的资源。若每帧建图，硬解实例会被反复创建；若按「每个素材来源一条常驻链」，会话数又随素材数增长。当前设计把链的粒度定为**轨道**，来源切换在链内完成，兼顾复用与资源上界（design D3）。

### 7.2 为什么把 Builder、Compiler 与 Flow 分开

- `Flow` 只表达运行期需要的两件事：拥有谁、从谁拉取。它不接触 `Timeline`，不包含编辑逻辑。
- `FlowBuilder` 是编辑期的可变视图，负责所有权转移和拓扑校验；`build()` 之后运行期不再改结构。
- `FlowCompiler` 把「时间线 -> 轨道链」的策略集中在一处。播放与导出可以注入不同工厂，但仍共用同一编译入口，避免结构行为漂移（design D13）。

### 7.3 为什么只有唯一输出

单一输出让 `Flow::execute()` 有确定的起点，也让「谁负责释放 token 槽位」有唯一归属。导出与播放是两张独立编译的图，各自拥有输出汇点，而不是一张图多个出口。

### 7.4 为什么增量粒度是「整条轨道链」

轨道内的片段增删不改变链结构，因此完全复用；轨道增删才需要建链或回收。这样常见的剪辑操作（移动片段、改 trim、换来源）不会触碰解码以外的图结构。轨道链作为整体回收，也保证不会留下无主的解码会话或悬空连接。

### 7.5 为什么 `validate()` 是浅检查

完整校验（可达性、无环、无重复）需要遍历全图。把环检测放进每次 `connect`/`set_inputs`，把存在性检查放进 `validate()`，可以把成本摊到编辑操作上，并让运行期入口保持简单。代价是：如果绕过 Builder 直接改内部结构，`validate()` 不会兜底。

### 7.6 当前错误类型是过渡形态

`FlowError`、`StageError` 目前是最小枚举，尚未接入统一的 `Expected`/错误码体系。调用方应按「错误码 + 阶段结果」两层处理：结构错误在编译期返回，运行期错误放在 `StageResult` 中，不要混用。

## 8. 常见误用

- **每帧调用 `compile()`**：它按结构变化设计，不是热路径。每 token 只应执行 `Flow::execute()`。
- **在 token 在途时重编译**：会移除或重连阶段，可能与正在执行的协程冲突。先停止泵并排空，或在会话层串行化。
- **保存被删除轨道的 `Stage*`**：删除轨道后该链的全部阶段被释放，指针立即悬空；合成阶段和未受影响链的指针才保持有效。
- **误以为 `connect` 会替换输入**：它只追加；需要替换时用 `set_inputs`。
- **依赖合成阶段输入的「连接顺序」当渲染顺序**：它只是稳定顺序；渲染全序由 `(layer, track, clip_id)` 决定。
- **忽略空图的执行结果**：没有输出时返回 `failed(invalid_flow)`，不是 `missing`。
- **把 `Flow` 当线程安全容器**：结构只读不代表阶段状态线程安全；并发 token 的状态保护在阶段与执行器层。
- **在 `build()` 后继续使用旧 `Flow`**：`build()` 已把内部图移出，旧对象为空。

## 9. 参考实现与测试

- 构建、执行、多输入顺序、非法拓扑：[flow_test.cpp](../tests/unit/flow_test.cpp)
- 每轨一条链、空时间线、工厂失败、增量复用与增删轨道：[flow_compiler_test.cpp](../tests/unit/flow_compiler_test.cpp)
- 阶段入口调度、取消检查与指标采集：[stage.hpp](../src/mediaflow/core/runtime/stage.hpp)
