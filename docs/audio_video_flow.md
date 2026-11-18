# MediaFlow 音视频双图架构

**建议采用：复用图的骨架，分离音视频的 typed 执行契约。**

> 本文记录音视频图架构的讨论结论与后续设计决策，描述目标架构而非当前已落地实现。实施拆分为 `video-flow` 与 `audio-flow` 两个 change，必须先完成前者。

## 1. 方案选择

音频和视频可以放进同一张 Flow，也可以由 PlayerGraph 统一装配两张独立 Flow。两种方案都可行，但代价不同。

| 方案 | 必要改造 | 主要问题 |
| --- | --- | --- |
| 单一 AVFlow | 把帧 Token 泛化为时间区间请求，把视频结果泛化为通用媒体结果，并让公共 Source 同时服务音视频分支 | 视频节点被迫感知音频载荷；帧与样本区间、背压与 Sink 语义混杂，容易退化成大量模式分支 |
| 独立 VideoFlow + AudioFlow | 提炼公共 DAG 骨架，统一 Source 与 epoch，分别定义音视频请求、结果和 Sink | 需要显式处理共享 Reader、多逻辑游标和跨图代次切换 |

选择第二种：**PlayerGraph 统一控制与资源所有权，VideoFlow 和 AudioFlow 保持独立数据契约。**

这里的独立不是复制两套 DAG 实现。连接、环检测、Executor 调度、取消、指标和增量编译仍然复用；分离的是媒体载荷、执行粒度与终端语义。

## 2. PlayerGraph 的含义

`PlayerGraph` 表示“一次 player 会话的图组合与资源根”，不是某一张 `core::Flow` 的别名。它负责：

- 持有 VideoFlow、AudioFlow 及其编译产物；
- 持有 SourceRuntimeRegistry 和 FlowEpochBarrier；
- 按轨道类型把统一 Timeline 分发给视频图和音频图；
- 协调 play、pause、resume、seek、speed、stop 与销毁顺序；
- 保证 SourceRuntime 比所有消费者阶段活得更久。

因此 PlayerGraph 的命名仍然贴切，无需改成 AVFlow。VideoFlow 是视频装配单元，AudioFlow 是音频装配单元，PlayerGraph 是二者及共享资源的组合根。

## 3. 复用骨架，分离 typed 契约

目标公共骨架：

```cpp
template <class Request, class Result> class BasicStage;
template <class Request, class Result> class BasicFlow;
template <class Request, class Result> class BasicFlowBuilder;
template <class Request, class Result> class BasicFlowCompiler;

using VideoStage = BasicStage<VideoRequest, VideoResult>;
using VideoFlow = BasicFlow<VideoRequest, VideoResult>;
using AudioStage = BasicStage<AudioRequest, AudioResult>;
using AudioFlowGraph = BasicFlow<AudioRequest, AudioResult>;
```

公共控制面：

```cpp
struct RequestContext {
  RequestId id;
  Epoch epoch;
  double speed;
  OutputKind output_kind;
  Deadline deadline;
  CancelView cancel;
};
```

### 3.1 公共部分

- 节点所有权、输入连接、重复输入与环检测；
- 非虚执行入口中的 Executor 切换、取消检查和 Metrics；
- FlowBuilder 的构建与 FlowCompiler 的轨道链增量复用；
- RequestContext、TrackId、ClipId、SourceId 等控制面类型；
- SourceRuntimeRegistry、SourceGate 与 epoch barrier；
- 播放与离线图的编译期组装机制。

### 3.2 视频契约

`VideoRequest` 表达一个帧时刻，包含 `timeline_ts`、活动轨道、clip plan、clips 和 scrub 信息。`VideoResult` 只包含视频需要的状态、`FrameRef` 与图层样本。

视频仍由协程按帧驱动，保留图层合成、背压以及 Preview/Encode 两类视频 Sink。

### 3.3 音频契约

```cpp
struct AudioRequest {
  core::RequestContext context;
  SampleRange timeline_range;
  AudioFormat output_format;
  std::vector<AudioClipRequest> clips;
};

struct AudioResult {
  core::StageStatus status;
  AudioBlock samples;
  SampleRange range;
  core::StageError error;
};
```

音频按时间线样本区间推进，不携带 `FrameRef` 或图层样本。图内部统一 planar float32；实时预渲染末端与离线输出末端才转换为 interleaved float32。

实时 Sink 写入无锁 ring，离线 Sink 输出确定的样本块。二者复用上游阶段，但节点不得读取 Sink 类型做模式分支。

### 3.4 明确否决的两种实现

- **不使用 `std::variant<VideoResult, AudioResult>` 作为统一结果**：这会让所有视频节点感知音频，并重新引入模式分支。
- **不复制一套 AudioDAG**：两份连接、取消、指标和增量编译实现会逐渐漂移。模板在编译期隔离载荷，不增加热路径动态分派。

## 4. 总体结构

```mermaid
graph TD
  TR[Transport<br/>epoch 唯一权威] --> EB[FlowEpochBarrier]

  subgraph PG[PlayerGraph：组合与资源根]
    EB
    SR[SourceRuntimeRegistry]
    VF[VideoFlow]
    AF[AudioFlow]
  end

  VF -->|帧请求| VS[Preview / Video Encode Sink]
  AF -->|样本区间请求| AS[Realtime / Offline Audio Sink]
  AS --> RB[SPSC 无锁 ring]
  RB --> DEV[IAudioOutput 设备回调]

  VF -->|消费者 + 逻辑游标 + epoch| SG[SourceGate]
  AF -->|消费者 + 逻辑游标 + epoch| SG
  SR -. 每个 SourceId 持有唯一 SourceRuntime .-> SG
  SG --> MR[唯一 MultiStreamReader]

  EB -. 作废旧请求并复位本地状态 .-> VF
  EB -. 停顿预渲染并复位本地状态 .-> AF
  EB -. 每个 Source 只 seek/flush 一次 .-> SG
```

视频典型链：

```text
Demux → VideoDecode → Upload → ColorConvert → Transform → Effect → TrackOut → Compositor → VideoSink
```

音频典型链：

```text
AudioSource → AudioDecode → AudioConvert → TimeStretch → AudioEffect → AudioMix → AudioSink
```

两条链共享 Source 与代次控制，不共享载荷或 Sink。

## 5. 共享 Reader：SourceRuntimeRegistry + SourceGate

### 5.1 每个 SourceId 只有一个 Reader

SourceRuntimeRegistry 在一次播放器会话内按 `SourceId` 持有唯一 SourceRuntime。SourceRuntime 聚合：

- 一个 MultiStreamReader 与容器元信息；
- 一个串行执行物理 read/seek/flush 的 SourceGate；
- 当前物理游标、epoch、打开/关闭状态和诊断计数；
- 各消费者注册信息，供 barrier 重置本地 demux、prefetch 和 decoder。

TrackRuntime 只保存 SourceId、SourceRuntime 的稳定引用，以及本消费者独立的逻辑游标、Demux、PacketPrefetcher 和解码状态。多个 TrackId 或音视频同时引用同一素材时，不得重复打开文件。

### 5.2 SourceGate 串行化逻辑游标事务

每次 Reader 访问必须携带：

- 消费者身份；
- 该消费者的逻辑游标；
- 当前 epoch；
- read、seek 或 flush 操作。

SourceGate 在同一 IO strand 事务中先验证 epoch，再确认物理游标是否对应该消费者的位置，必要时完成 seek，最后执行读取。

不同消费者的逻辑游标不一致时，仅靠 mutex 无法判断 Reader 当前属于哪个位置。Gate 必须把“定位 + 读取”作为一个串行事务，并让结果与该消费者、游标和 epoch 绑定。

连续读取可以保持游标 lease，减少消费者切换与 seek 放大。发生切换时允许吞吐退化，但结果必须与独立读取一致；不得偷偷重开 Reader 规避约束。

### 5.3 Prefetch 双重校验

PacketPrefetcher 的每次后台读取都必须携带消费者、逻辑游标和 epoch，并在两个时点验证：

1. 发出读取前；
2. 读取完成、准备入队前。

游标或 epoch 已变化时，完成结果必须作废，不能重新进入有界缓存。仅给 Reader 加锁只能消除数据竞争，不能解决游标覆盖和旧代次数据穿透。

## 6. Epoch：Transport 权威与跨图 barrier

Transport 是播放会话 epoch 的唯一权威。Reader 内部代次只用于诊断，不能反向驱动播放器。TokenAdmission 槽位归零也不等于旧协程已经执行完毕，因此 SourceGate 需要独立 barrier。

seek 或 speed 突变时，FlowEpochBarrier 按以下顺序执行：

1. **停发新请求并发布新 epoch**：旧视频请求通过 CancelView 失效，音频原子代次立即可见。
2. **收束旧生产者**：等待旧视频在途协程结束，停顿音频预渲染；实时回调不参与等待，只按代次填静音。
3. **逐 Source 执行一次物理 seek/flush**：由 SourceGate 作废旧 read/prefetch，不允许每个消费者重复定位 Reader。
4. **重置两图本地状态**：demux、decoder、converter、effect、time-stretch 和 ring 按参与者的图归属复位。
5. **发布新锚点并恢复生产**：重新预填后再恢复请求发放和设备输出。

以下事件不得伪造 seek epoch：

- pause/resume：只重锚播放头并清理超前缓冲；
- mute/solo、音量和纯渲染参数更新：只影响后续请求；
- stop/shutdown：走生命周期停止，不创建新的播放代次。

只使用 epoch 也不够：它不能让 AVFormatContext 的并发访问变安全。SourceGate 与 epoch barrier 必须同时存在。

## 7. 音频实时约束

AudioFlow 的协程只能运行在预渲染线程或离线程。设备回调只读 SPSC 无锁 ring，负责部分拷贝、欠载填静音和原子统计。

设备回调内禁止：

- 执行 DAG 或 AudioFlow；
- 调用 FFmpeg 或访问容器；
- 堆分配；
- 互斥锁、条件变量或其他等待；
- 日志及其他可能阻塞的操作。

即使把节点接口改成同步 render，也不能让回调直接执行音频图，因为 IO 和解码抖动仍会迫使回调等待。

离线 Sink 没有设备时钟和欠载概念。输入未就绪时应等待协程或返回显式错误，不能填静音冒充完成。

## 8. 变速、静音与倒放

- 默认 TimeStretch 变速不变调；变调重采样只能作为显式图参数。
- speed 突变通过新 epoch 清空插值历史；片间或源区间不连续也重置 TimeStretch。
- mute/solo 是等长显式静音，不改变拓扑、效果延迟或 epoch。所有轨静音时仍输出时长正确的样本流。
- 播放与离线输出复用相同时间映射、阶段和参数轨迹；效果延迟通过预卷与尾部裁剪处理，保证输出长度不变。

倒放采用“容器正向读取/解码 + 有界 PCM 缓存反向消费”，禁止播放期反向 seek 或全局负播放头。

首个端到端切片在停播装配期：

1. 协商输出格式并检查 Source、区间和缓存预算，默认总预算 256 MiB；
2. 经 SourceGate 正向 seek/read/decode/drain，按 PCM 时间戳精确裁剪并保存 planar float32；
3. 新缓存完整成功后原子替换旧缓存，失败时清理部分缓存并显式报错；
4. 播放期只读缓存，通过 warp 和块内反序实现 reverse。

该缓存路径播放期容器读取必须为零。超出预算必须失败，不得另开 Reader 或无限增长缓存。通用正向 AudioFlow 仍可通过 SourceGate 流式读取。

## 9. 生命周期与平台边界

- play/resume：从 Transport 锚点清理超前样本，预填后启动设备；resume 不伪造 seek epoch。
- tick：按水位推进 10–20ms 音频块，在片段边界切分，部分写 ring 时保留余量。
- seek/speed：经过统一 epoch barrier，两图复位后重新预填。
- stop/shutdown：先停止生产和设备、join 平台线程，再释放 AudioFlow、SourceRuntime 和 VideoFlow。

Windows 使用可替换的 WASAPI `IAudioOutput` 后端，公共 core/editor/pipeline 不得包含 Windows SDK 类型。iOS/Android 后续在相同抽象下注入各自后端。未注入音频设备时保留纯视频行为；声明需要音频输出但装配失败时必须显式报错。

AAC-LC 编码后端由已归档的 `audio-export` capability 提供。离线 AudioFlow 之后的导出图装配不属于本双图骨架。

## 10. 实施顺序与验收切片

1. 先完成 `video-flow`：类型化 Basic 骨架、VideoFlow/PlayerGraph、SourceRegistry/SourceGate 和 epoch barrier，并保持纯视频行为不变。
2. 再完成 `audio-flow`：AudioRequest/AudioResult、音频阶段、实时/离线 Sink、PCM 缓存、player 生命周期与平台后端。
3. 不在同一步重写视频算法，不保留旧/新图或单/双 Reader 的长期兼容分支。

首个真实验收切片固定为：

- 单个 H.264/AAC MP4；
- 单视频轨 + 单音频轨；
- 前半正放、后半倒放；
- Windows 默认音频设备；
- 自动统计缓存、解码、非零样本、reverse、播放期容器读取、underrun、设备回调和错误，并自动退出。

## 11. 对应规划

- [video-flow 设计](../openspec/changes/video-flow/design.md)：公共类型化骨架、PlayerGraph、SourceGate 与 epoch barrier。
- [audio-flow 设计](../openspec/changes/audio-flow/design.md)：AudioFlow、音频阶段、实时 ring、PCM 倒放缓存和平台输出。
- [Flow 现有实现说明](flow.md)：当前视频 Flow、FlowBuilder 与 FlowCompiler 的职责和接口。
- [Stage 现有实现说明](stage.md)：当前视频 Stage、结果类型和多轨汇合语义。
