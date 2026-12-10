## Context

见 `proposal.md` 的 Why。当前 `core::Stage` 固定返回含 `FrameRef/LayerSample` 的 `StageResult`，`Token` 固定表达帧时刻，`FlowCompiler` 虽可注入节点工厂但仍绑定上述类型；`PlayerGraph` 每轨持有一个 `MultiStreamReader`，后台 PacketPrefetcher 又可自主推进读取位置。

本设计保持 C++20、平台无关核心和协程 IO/解码约束。FFmpeg 只存在于适配实现，视频渲染继续经 HAL；不为音频引入平台分支，也不在实时回调执行 barrier。

## Goals / Non-Goals

**Goals:**

- 用一套类型化公共骨架承载视频与后续音频，编译期隔离载荷，运行期复用 DAG/调度/取消/指标/增量编译。
- 纯视频外部行为不变，PlayerGraph 成为可扩展的组合根。
- 每个 SourceId 只有一个读取器，逻辑游标、后台预读和 epoch 都有明确所有权。
- seek/speed 的跨图刷新具备可测试的 barrier 顺序。

**Non-Goals:**

- 不实现 AudioFlow、音频阶段、设备输出或 AAC 编码。
- 不重写视频解码、色彩、合成与渲染参数模型；TokenPump 的准入容量与背压模型保留，本 change 只在 D7 增加位置解析与迟到丢弃。
- 不让核心类型依赖 libav，不承诺同源多游标与单游标读取具有相同吞吐。

## Decisions

### D1: 公共控制面 + 模板化 DAG，视频使用显式类型别名

新增公共 `TokenContext`，包含 `id/epoch/speed/output_kind/deadline/CancelView`；`VideoToken` 增加 `timeline_ts/active_tracks/clip_plan/clips/scrub`。`TrackId/ClipId/SourceId/OutputKind` 等公共标识继续留在 core。

将现有实现迁移为：

```cpp
template <class TokenT, class Result> class BasicStage;
template <class TokenT, class Result> class BasicFlow;
template <class TokenT, class Result> class BasicFlowBuilder;
template <class TokenT, class Result> class BasicFlowCompiler;

using VideoStage = BasicStage<VideoToken, VideoResult>;
using VideoFlow = BasicFlow<VideoToken, VideoResult>;
```

`StageStatus/StageError` 作为公共处理状态保留；`VideoResult` 独占 `FrameRef` 与图层样本。`BasicStage` 的非虚入口继续负责 Executor 切换、入口/调度后取消检查和 Metrics；派生类只实现 `on_execute`。`BasicFlowCompiler` 保留轨道链复用、合成与 Sink 工厂，视频工厂迁移到 `VideoStage`。

不把 `StageResult` 改成 `std::variant<VideoResult, AudioResult>`：variant 会让每个视频节点感知音频并重新引入模式分支。也不复制一套 AudioDAG：连接、取消和增量编译错误会在两套实现间漂移。模板只在编译期实例化对应媒体类型，不增加热路径动态分派。

### D2: VideoFlow 是视频装配单元，PlayerGraph 是组合根

新增 editor 层 `VideoFlow`，拥有 `VideoFlowCompiler`、视频 TrackRuntime 和预览 Sink；`PlayerGraph` 拥有 `VideoFlow`、`SourceRuntimeRegistry` 与 `FlowEpochBarrier`。PlayerGraph 的 `flow()` 等旧内部入口随 player 调用一起迁移到明确的视频访问器，不长期保留含混别名。

`PlayerGraph` 的命名含义是「一次 player 会话的图组合与资源根」，不是 `core::Flow` 的别名。本 change 只注册视频参与者，但 barrier 和 SourceRegistry 的接口从开始就接受多个图参与者；`audio-flow` 后续新增 AudioFlow 时不再改核心骨架。

VideoFlow 编译时按轨道类型筛选视频子时间线。无音频参与者和纯视频输入仍走同一视频实现，不增加空音频节点或空设备。

### D3: SourceRuntimeRegistry 按 SourceId 持有唯一 SourceRuntime

`SourceRuntime` 聚合：

- 一个 `ffmpeg::MultiStreamReader` 与容器元信息；
- 一个 `SourceGate`，串行执行物理 read/seek/flush；
- 当前物理游标、epoch、打开/关闭状态和诊断计数；
- 各消费者注册信息，供 barrier 重置本地 demux/prefetch/decoder。

TrackRuntime 只保存 SourceId、指向 SourceRuntime 的稳定引用，以及本视频链独立的 DemuxStage、PacketPrefetcher、参数集和解码探测状态。多个 TrackId 引用同一 SourceId 时复用 SourceRuntime；不再在 TrackRuntime 内 `make_unique<MultiStreamReader>()`。

Registry 可由 editor 以 PIMPL/适配器持有，公共 editor/core 头不出现 `AVFormatContext` 或其他 libav 类型。SourceRuntime 的生命周期必须先于所有消费者阶段结束，PlayerGraph 析构顺序以声明顺序和显式 shutdown 共同保证。

### D4: SourceGate 串行化「逻辑游标事务」，不是只加 mutex

`IEncodedPacketSource` 扩展为携带消费者标识、逻辑游标与 epoch 的访问形式，VideoDecode/Demux 调用链把 VideoToken 控制面向下传递。`SharedPacketSource` 在 IO strand 上调用 SourceGate；每次事务先验证 epoch，再保证物理游标对应该消费者的位置，最后执行 read 或 seek/flush。

若不同消费者逻辑游标不一致，gate 必须在同一串行事务内完成必要 seek 与读取，并递增 Source 的物理段号；消费者已取到本地 prefetch 的包仍按其消费者、游标和 epoch 验证，reader 内部分流队列不得被另一游标冒充。连续读取尽量保持游标 lease，避免每包 seek；发生消费者切换时允许退化吞吐，但结果必须与独立读取一致。

PacketPrefetcher 不再能凭一个无上下文的 `next(kind)` 永久自主读：每次后台读取都带注册消费者、当前逻辑游标与 epoch，完成后再次验证代次。切换游标时先作废旧预读事务；只有有效事务可补充有界缓存。barrier 的 Source seek 由 gate 统一执行，各 Demux/Prefetcher 只重置本地状态，不再次 seek/flush reader。

**有界预算与可中断定位**（与 D7 一起构成本 change 的 Source 契约）：

- 每个 SourceRuntime 持有按流的硬预算（默认 64 MiB，按 `ContainerInfo` 的流时长分配，不按包数）。事务在读取前检查预算；预算已满时不继续 `av_read_frame`，而是向该消费者返回「暂时不可前进」，由上游按背压等待——现有「超限只告警继续」的行为必须替换。
- 未被任何已注册消费者订阅的流，不得无条件入队累积：在 Source 打开时按订阅集合决定是否 `AVDISCARD_ALL` 或按有界丢弃策略处理，保证纯视频阶段不会把整片音频缓存进内存。
- reader 必须安装 `AVIOInterruptCB` 并在门控层持有 abort flag：barrier 定位前先置 abort，使正在进行的阻塞 `av_read_frame` 有界返回，再执行 seek/flush，随后复位。没有这一项，D5 第 3 步的「一次定位」在慢盘或网络源上无时限保证。

备选「每轨保留 reader」会破坏唯一 Source 契约；「reader 外加一把锁」只能消除数据竞争，不能解决游标覆盖与旧代次入队，均否决。

### D5: Transport 权威 epoch，FlowEpochBarrier 编排两阶段刷新

Transport 只负责产生新 epoch 和目标状态，不直接操作 reader。PlayerGraph 的 `FlowEpochBarrier` 注册 VideoFlow、未来 AudioFlow 和 SourceRuntimeRegistry，按以下顺序执行：

1. 停发新请求，记录新 epoch；旧视频 token 由 CancelView 失效，音频原子代次立即可见。
2. 收束旧视频在途协程并停顿音频预渲染生产者；实时回调只读代次、填静音，不参与等待。
3. 在 IO 控制面逐 Source 执行一次 `seek + flush` 事务（先置 abort 打断在途阻塞读，见 D4），作废旧 read/prefetch。
4. 各参与者重置本地 demux、decoder、converter、effect、time-stretch 与 ring；参数突变但不换读取位置时不做此流程。
5. 发布新 epoch 的图快照与播放锚点，重新预填后恢复请求发放。

pause/resume 只重锚播放头并清超前缓冲，不伪造 seek epoch；stop/shutdown 使用生命周期停止而非新播放代次；mute/solo、音量与纯渲染参数更新不进入 barrier。

### D6: 迁移以行为回归为门槛，不做双实现长期共存

先把现有类型机械迁移到 `Basic*<VideoToken, VideoResult>` 并跑全量视频测试，再替换 PlayerGraph reader 所有权，最后接入 SourceGate/barrier。每一步只保留一套实现，不增加 feature flag 或旧/新图并行分支。

### D7: 播放态时间线位置与迟到丢弃

时间权威只有一个：`Transport` 的时间线位置。视频不引入独立主时钟，也不以「已处理帧数」推进时间。

- **播放态位置**：`pos = (steady_now - anchor) × rate`，anchor 在 play/resume/seek 时重置，暂停冻结。driver 每拍用单调时钟重算 pos，不再使用 `next_tick_ += frame_interval` 式累加，避免调度抖动永久累积。
- **接口**：`Transport` 增加锚点语义（记录 `anchor_pos` 与 `anchor_now`，由 driver 提供单调时钟读数求 pos）；`advance(elapsed)` 保留给导出等名义推进路径。位置口径本身由 `audio-flow` D11 定义，本 change 只实现视频侧消费。
- **帧号反演**：`index = round(pos × fps)`（就近取整）；同一 index 连续命中时只发放一次，落后超过一帧时直接跳到当前 index，被跳过的时刻计入 `dropped`。
- **迟到**：token 截止预算按名义帧间隔给出；无空槽或已超时即丢弃，MUST NOT 阻塞时钟、回退位置或改写时间基准。
- **不触发 epoch**：迟到丢弃是稳态行为，不递增 epoch、不 seek、不重建图；只有 seek/speed 突变才走 D5 的 barrier。
- **导出不受影响**：离线路径仍按时间线映射逐个产出，不参与丢帧判定。

## Risks / Trade-offs

- [模板迁移扩大编译错误面] → 先机械类型迁移并保持视频测试逐阶段通过，不在同一步改视频算法。
- [同源多逻辑游标频繁 seek 降低吞吐] → 连续读 lease、合并事务和有界预读降低切换；正确性优先并记录切换/seek 指标，禁止偷偷重开 reader。
- [后台 prefetch 把旧游标或旧 epoch 包重新入队] → 请求和完成两次校验消费者/游标/epoch，barrier 作废旧事务并只重置本地缓存。
- [barrier 等待音频回调造成死锁] → 回调从不参与握手，只填静音；所有等待发生在控制面，销毁先停设备再释放资源。
- [一次 Source seek 被每个消费者重复执行] → SourceGate 独占物理定位，消费者只接收 reset 通知，并以调用计数测试验证。
- [共享 Source 在预算压力下继续读取造成内存无界] → 门控层执行硬预算并背压生产者；未订阅流按声明策略丢弃，用长短不一的音视频流测试覆盖。
- [阻塞 read 无法被 seek 打断导致 barrier 无时限] → reader 安装 interrupt callback 与 abort flag，定位前先置 abort；用可注入延迟的 reader 验证 seek 有界返回。
- [墙钟位置反演与时钟时刻取整不一致导致选帧回退或重复] → 统一 `round(pos × fps)` 规则，反演与时刻计算用同一单测对照，同一帧号不重复发放。
- [公共头意外暴露 FFmpeg 类型] → Registry/Gate 接口放在适配层或使用不透明声明，增加 core/hal/editor 公共头扫描。

## Migration Plan

1. 引入 TokenContext、VideoToken/VideoResult 和 Basic* 模板，迁移全部视频 Stage/Flow/Compiler 与测试，确认既有输出不变。
2. 引入 VideoFlow 和 PlayerGraph 组合根，保持每轨 reader 暂时不变，完成 player/editor 接口迁移。
3. 把 reader 所有权迁移到 SourceRuntimeRegistry，再让 SharedPacketSource/Demux/Prefetcher 携带游标与 epoch。
4. 接入 FlowEpochBarrier 和 Transport 事件，完成 seek/speed/参数更新及多消费者回归。
5. 落地 D7：Transport 锚点语义、driver 墙钟位置推进、帧号反演与迟到丢弃，完成播放/暂停/seek 的时序回归。
6. 全量构建、测试与平台边界扫描通过后，才允许开始 `audio-flow`。回滚任一实施步骤按该步骤恢复调用方，不保留双图或双 reader 兼容开关。
