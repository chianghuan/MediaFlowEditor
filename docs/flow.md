# MediaFlow Flow、FlowBuilder 与 FlowCompiler

本文说明运行时持久图的三层对象：`Flow`、`FlowBuilder`、`FlowCompiler`，以及它们的职责边界、增量重建规则和设计意图。协程与执行器语义请先阅读 [coroutine_executor.md](coroutine_executor.md)；阶段接口见 [stage.md](stage.md)；时间线查询与时间映射见 [timeline.md](timeline.md)；拖动式 seek 的取消与解码策略见 [scrub.md](scrub.md)。

源码：

- [flow.hpp](../src/mediaflow/core/runtime/flow.hpp) / [flow.cpp](../src/mediaflow/core/runtime/flow.cpp)
- [flow_builder.hpp](../src/mediaflow/core/runtime/flow_builder.hpp) / [flow_builder.cpp](../src/mediaflow/core/runtime/flow_builder.cpp)
- [flow_compiler.hpp](../src/mediaflow/core/runtime/flow_compiler.hpp) / [flow_compiler.cpp](../src/mediaflow/core/runtime/flow_compiler.cpp)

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

### 2.1 运行期 DAG（含规划中的阶段）

下图把当前已实现的运行时基础设施与后续 change 落地的具体阶段放在同一张逻辑图上。绿色实线为已实现，黄色虚线为规划中；播放与导出实际是两张独立编译的 `Flow` 实例，图中共用节点只表示复用同一套 Stage 实现，不代表共享实例。

```mermaid
graph LR
  TP[TokenPump<br/>已实现]

  subgraph VideoTrack["每条视频轨道：一条持久链（FlowCompiler 生成）"]
    direction LR
    DM[DemuxStage<br/>规划] --> VD[VideoDecodeStage<br/>规划]
    VD --> UP[UploadStage<br/>规划]
    UP --> CC[ColorConvertStage<br/>规划]
    CC --> TF[TransformStage<br/>规划]
    TF -. 可选效果 .-> FX[VideoEffectStage<br/>规划]
    FX -.-> TR[TransitionStage<br/>规划，位置待定]
    TF -.-> TR
    TR --> TO[TrackOutStage<br/>规划]
  end

  subgraph VideoGraph["视频合成与汇点"]
    CP[CompositorStage<br/>规划，继承 EffectStage]
    PS[PreviewSinkStage<br/>规划]
    VE[VideoEncodeStage<br/>规划]
    MX[MuxerStage<br/>规划，导出装配层持有]
  end

  TO --> CP
  CP -. 播放 Flow .-> PS
  CP -. 导出 Flow .-> VE
  VE --> MX
  TP -. token/槽位 .-> PS
  TP -. token/槽位 .-> VE

  subgraph AudioGraph["音频：独立音频图实例（同步 render，非协程 Stage/Flow）"]
    direction LR
    ADM[AudioDemuxStage<br/>规划] --> ADC[AudioDecodeStage<br/>规划]
    ADC --> RS[ResampleStage<br/>规划]
    RS --> TS[TimeStretchStage<br/>规划]
    TS --> AE[AudioEffectStage<br/>规划]
    AE --> AM[AudioMixStage<br/>规划]
    AM -. 播放音频图 .-> AO[AudioOutputStage<br/>规划]
    AM -. 导出音频图 .-> AES[AudioExportSink<br/>规划]
    AES --> AEN[AudioEncodeStage<br/>规划]
    AEN --> MX
  end

  classDef done fill:#e8f5e9,stroke:#2e7d32,color:#1b5e20;
  classDef planned fill:#fff8e1,stroke:#b26a00,stroke-dasharray:5 3,color:#5d4037;
  class TP done;
  class DM,VD,UP,CC,TF,FX,TR,TO,CP,PS,VE,MX,ADM,ADC,RS,TS,AE,AM,AO,AES,AEN planned;
```

阅读这张图时注意：

- 箭头从左到右表示**逻辑数据/阶段关系**；实际执行仍然是汇点向上游拉取（`PreviewSinkStage` 拉 `CompositorStage`，合成器再拉各轨道链）。
- 每条视频链的 `TrackOutStage` 是 `CompositorStage` 的一个输入。`CompositorStage` 通过 `join_tracks()` 等齐全部轨道，再按 [stage.md](stage.md) 中的 `(layer, track, clip_id)` 全序串行消费；它应继承已实现的 `EffectStage`，但具体实现尚未落地。
- `TransitionStage` 的计划位置在 `TransformStage` 与 `TrackOutStage` 之间，参数通道和 A/B 子链形态仍由视频合成 change 收口；图中虚线只表示计划关系，不是当前编译器的固定拓扑。
- 播放与导出分别编译：播放视频 Flow 的汇点是 `PreviewSinkStage`，导出视频 Flow 的汇点是 `VideoEncodeStage`；两者不会在同一 `Flow` 里同时作为输出。
- 音频图不是视频使用的协程 `Stage`/`Flow`：其节点接口为 `void render(AudioSpan out, AudioRange r)`，在音频渲染回调或预渲染线程内同步执行，禁止挂起、加锁与堆分配（见 [audio-pipeline 设计](../openspec/changes/audio-pipeline/design.md) D7）。上图音频子图只表示逻辑阶段关系，`AudioDemuxStage` 等不继承 [stage.md](stage.md) 中的 `Stage`；末端同样按播放/导出二选一。`MuxerStage` 由导出装配层持有，视频链不得独占其生命周期；视频包与音频包提交到同一个 `MuxerStage`。
- 缩略图是第三张独立图，固定为 `DemuxStage → VideoDecodeStage → ScaleStage → ThumbnailSinkStage`，不接入合成与音频链。
- 链内节点顺序由 `TrackChainFactory` / `CompositorFactory` 决定；上图表达的是规划组成，不是 `FlowCompiler` 硬编码的节点顺序。

### 2.2 `AudioEffectStage` 的设计考量（规划）

`AudioEffectStage` 是音频轨内的基础效果节点，负责增益、淡入淡出与限幅，位于 `TimeStretchStage` 之后、`AudioMixStage` 之前。它与已实现的视频 `EffectStage` **只有名字相似，没有继承关系**：

| 维度 | 视频 `EffectStage`（已实现） | 音频 `AudioEffectStage`（规划） |
| --- | --- | --- |
| 接口形态 | `Task<StageResult> on_render(...)`，协程 | `void render(AudioSpan out, AudioRange r)`，同步 |
| 调度位置 | 所属 `Executor` / strand | 音频渲染回调，或预渲染线程 |
| 汇合方式 | `join_tracks()` 等齐全部上游轨道 | 单轨链内顺序执行，不跨轨汇合 |
| 排序语义 | 按 `(layer, track, clip_id)` 全序消费 | 无渲染列表，样本区间本身有序 |
| 实时约束 | 可 `co_await` 挂起 | 禁止挂起、加锁、堆分配 |
| 延迟 | 不上报 | 必须上报 `effect_latency` |

#### 为什么不能复用 `EffectStage`

`EffectStage` 解决的是「多轨并行产出、按图层全序串行消费」。音频侧的多轨汇合发生在 `AudioMixStage`，而 `AudioEffectStage` 是单轨链内的处理节点：输入是连续样本区间，处理顺序由链结构决定，不存在需要排序的 `LayerSample` 列表。若强行为音频复刻 `EffectStage` 的汇合与排序，既没有对应的多轨输入，也会把「可挂起」这一视频契约错误地带进实时路径（D7）。两者共享的只是「固定顺序的处理阶段」这一抽象，而不是基类。

#### 关键契约

- **实时安全**：效果节点在音频回调路径上同步执行，回调内只允许纯计算与预先分配好的状态；不得挂起、不得加锁、不得堆分配。需要 I/O 或分配的工作放在预渲染线程，写入无锁环形缓冲后再由回调消费。
- **延迟强制上报**：`latency` 是节点能力的一部分，参与 `audio_schedule(T) = T - (device_latency + effect_latency)`（D9）。带 look-ahead 的限幅等算法必须显式声明算法延迟；未上报导致可观测音画偏移视为缺陷。离线导出的预卷与尾部裁剪依赖这一数值。
- **参数可重放**：增益与淡入淡出包络按 token 下发的参数轨迹求值，节点不得读取全局编辑状态，也不得自行解释 speed。参数突变或 epoch 递增时，包络与限幅器历史必须在声明的 flush 序列内重置，不得跨 epoch 复用插值状态（D14）。
- **输出长度不变**：增益、淡入淡出、限幅都是等长处理，输出样本数恒等于输入。任何会改变长度的算法都不能塞进本节点，只能通过「声明延迟 + 预卷/裁剪」表达，否则时间线与音轨会错位。
- **格式边界固定**：输入输出均为 planar float32。节点不处理 interleaved 布局，也不做采样率转换；planar ↔ interleaved 只在设备或离线输出边界完成一跳。
- **不决定静音**：mute / solo 属于时间线语义，由混音阶段按区间补等长显式静音。效果节点即便在静音区间被跳过，也不得缩短输出或提前结束该轨，它只处理「传进来的样本」。
- **播放与导出一致**：播放与导出各自持有独立的音频图实例，但共用同一个 `AudioEffectStage` 实现与同一条参数轨迹；节点内禁止按 `output_kind` 分支，相同输入与参数轨迹必须产出相同样本（确定性契约）。
- **非目标**：不涉及具体效果算法的参数自动化、母带级处理与效果链重排；本节点只覆盖增益、淡入淡出、限幅三类基础处理。

## 3. `Flow` 接口

| 接口 | 含义 |
| --- | --- |
| `Task<StageResult> execute(const Token&)` | 从 `output()` 开始拉取整个图；没有输出时返回 `failed(invalid_flow)` |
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
| `TrackChainFactory` | `Stage*(FlowBuilder&, TrackId)` | 必须把新建阶段加入 builder，并返回链末端阶段；返回 `nullptr` 表示失败 |
| `CompositorFactory` | `Stage*(FlowBuilder&, const std::vector<TrackId>&)` | 接收按升序排列的轨道列表，其顺序即连接顺序；返回 `nullptr` 表示失败 |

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
- 阶段入口调度与上游返回值：[stage.cpp](../src/mediaflow/core/runtime/stage.cpp)
