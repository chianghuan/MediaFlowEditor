## Context

当前项目只有时间线数据模型与 OpenSpec 骨架，尚无运行时执行层。本次设计要解决的是「时间线如何稳定、可控地变成屏幕上的帧」，约束来自项目基础限制（`openspec/config.yaml`）：平台无关核心、C++20 协程、硬件解码与平台渲染必须抽象隔离。

关键外部约束：

- 视频解码与渲染是平台异步 API（VideoToolbox / MediaCodec、Metal / Vulkan|GL），回调时机不在引擎控制内。
- 音频渲染是实时回调（AVAudioEngine render block / AAudio|Oboe callback），回调内不能挂起、加锁或分配内存。
- 导出没有实时约束，但要求不丢帧、输出有序。

## Goals / Non-Goals

**Goals:**

- 由时间线模型编译出一张可复用的运行时 DAG，节点可跨帧复用（含解码器实例）。
- 用 token 表达「需要时间线上某一时刻的素材」，实现统一驱动、可取消、可背压。
- 多轨并行执行、按图层顺序合成，单 token 驱动全部活动轨道。
- 播放与导出运行时为两张独立图实例，由同一编译器与同一套节点实现生成；统一锚点是编译源头，而非共享实例。
- 建立时钟/传输模型：固定 fps 令牌节拍（CFR）作为当前实现，时钟源与 driver 解耦。
- 音频使用独立图，建立音画同步与延迟补偿机制，seek 时双图原子刷新。

**Non-Goals:**

- 不实现按素材原始 pts 驱动 token 的模式（byPts）。本期只保证时钟源接口能容纳它，不实现 demux 预读/重排与 PTS 探针。
- 不实现投机预取：预取深度由播放槽位（K）与导出窗口（D）承担；源级预读/重排只以节点内部按时间索引的缓存表达（D14）。
- 不定义具体编解码器、色彩空间转换公式、合成混合算法等节点内部实现。
- 不含 UI、时间线编辑操作、工程文件格式。
- 不含音频 effect 的具体算法与参数自动化细节。

## Decisions

### D1: 三个平面分离（控制面 / 数据面 / 执行面）

```
控制面   Token { id, epoch, timeline_ts, speed, output_kind, active_tracks }
数据面   FrameRef { 引用计数纹理 / CVPixelBuffer / AHardwareBuffer }
执行面   Executor { 平台解码队列 / 合成线程 / 渲染线程 / 导出线程池 }
```

理由：帧一旦进入 token，背压就退化为内存所有权问题，取消会变成泄漏。分离后 token 始终是小对象，帧的生命周期由引用计数与槽位共同约束。

备选：token 直接携带帧（简单，但背压、取消、零拷贝全部失效）——否决。

### D2: 节点接口为「token 进、帧出」的协程拉取

```cpp
Task<FrameRef> execute(const Token& tok);
```

控制流向下游，数据流沿返回值向上游回溯。从 driver 视角是 push，从节点视角是 pull，因此不需要节点级输入队列。

备选：纯 push + 每节点输入队列。需要为每个节点调队列深度，丢帧策略分散在各处，延迟不可预测——否决。

### D3: 图编译两阶段（结构持久 + 每 token 动态解析）

```
[Timeline] --结构编译(编辑时增量)--> [Topology: 每轨一条持久链]
                                            Demux -> Decode -> Color -> TrackOut
[Token] --解析(timeline_ts)--> 每轨的 { clip, 源时间, 变换参数 }
```

- 拓扑按轨道持久，节点对象与解码器实例复用，不按帧重建。
- token 到达时查询「该时刻哪些轨道有素材」，无素材轨道返回 empty 结果。
- 转场区间内单轨需要两个 clip，此时 track 内再分裂为 A/B 子链 + alpha。

理由：避免每帧建图的开销；动态部分只保留必要的查询。

备选：每帧实例化子图（灵活但对象与解码器创建成本高，尤其硬解实例）——否决。

### D4: 多轨扇出与有序汇合

```
               +--> track A chain --+
Driver --tok-->|--> track B chain --+--> [Compositor] --> [Sink] --> release slot
  fanout       +--> track C chain --+
```

- fan-out 为每条活动轨道派生共享 epoch/deadline 的子 token。
- 各轨链作为独立协程在调度器上并行（解码挂起时线程不空转）。
- Compositor 用 `when_all` 等待全部子结果，但 GPU 合成 pass 必须按图层顺序串行：并行产出、有序消费。
- 结果携带 `missing | failed | ok` 语义：单轨失败不得整帧丢弃，使用占位/上一帧策略，策略显式定义在节点层。

### D5: 背压 = token 槽位，不是队列

固定 K 个槽位：driver 只有取到空槽才能产生 token，sink 呈现完成后释放槽位。内存上界 = `K × 活动轨道数 × 单帧尺寸`。

- 播放态：`K = 2..3`，超时未就绪即丢帧（按 deadline 判定），绝不阻塞播放时钟。
- 导出态：`K = 流水线深度`，不丢帧，帧按 pts 排序后由 muxer 串行写出。
- 槽位/窗口深度同时就是预取深度：帧 n 呈现时 `n+1..n+K-1` 在途解码，不引入独立的预取机制；投机预取（无 token 驱动的预解码）为 Non-Goal，真机数据证明需要时再评估 token 优先级机制。

### D6: 时钟与传输分离，本期只实现 CFR 时钟源

```
Transport { playhead, speed, epoch, state } -> IClockSource -> emit token(timeline_ts)
```

- `FixedIntervalClock`：`t = n / fps`，纯计算，无外部依赖。
- 预留 `SourcePtsClock`（byPts）实现位：需要 `peekNextPts()` 且与 demux 预读缓冲共享，届时时钟源需挂到源节点并引入控制面/数据面耦合；本期不实现。
- driver 只负责「取槽位 → 向 ClockSource 要时间 → 发放 token」，不承担时钟职责。

备选：driver 内置 fps 计时。切换 byPts 时必须改 driver 内部，耦合过深——否决。

### D7: 音频独立图，不共用协程执行路径

```
视频节点:  Task<FrameRef> execute(const Token&)       // 协程，挂起安全
音频节点:  void render(AudioSpan out, AudioRange r)   // 实时回调，禁止挂起/加锁/分配
```

两者共享时间映射与参数模型，但不共享执行器。音频 effect 链在渲染回调内同步执行，或由预渲染线程填充无锁环形缓冲后由回调消费。

备选：音频节点也实现协程接口，在专用音频执行器上运行。当解码/IO 抖动导致协程挂起时，音频回调无法等待，只能引入阻塞或降级——否决。

### D8: 视频主时钟，音频做误差修正

```
anchor: 视频帧呈现时刻 M 对应时间线 P
目标:   target(now) = P + (now - M) * speed
误差:   e = actual_played - target
```

修正分层：

| 误差量级 | 处理 |
| --- | --- |
| `< 2ms` | 忽略 |
| `2ms ~ 100ms` | 重采样比率微调 `1 + k*e`，限幅 ±0.3% |
| `> 100ms` | 硬重同步：跳到目标位置（丢弃/补静音），重置 anchor |
| 连续失败 | 回退为音频自由运行的降级模式，视频追帧 |

### D9: 延迟补偿在呈现时刻对齐

音频「渲染的样本」不等于「听到的时刻」，视频「合成的帧」不等于「上屏的时刻」。

```
audio_schedule(T) = T - (device_latency + effect_latency)
video_present(T)  = T - (decode_latency + composite_latency + present_latency)
```

音频 effect 节点必须上报 latency；延迟值作为节点能力暴露给同步控制器。

### D10: epoch 取消与双图原子刷新

- `Transport.epoch` 是唯一权威状态，seek/参数突变时自增。
- 视频侧：在途 token 在下一个 `co_await` 点检查 epoch 并退出；**取消路径必须归还槽位**，否则多次 seek 后流水线死锁。
- 音频侧：render 回调只读原子 epoch，发现变更后填充静音并请求上游重置，不在回调内做重活。
- 两图都必须在同一 epoch 下重建，禁止单边 flush。

### D11: 协程与 Executor 亲和

- 平台异步回调通过 awaiter 的 `await_suspend` 桥接，恢复时绑定节点所属 executor（解码队列 / 渲染线程）。
- 渲染节点必须切回渲染 executor 后才能提交 GPU 命令，接口层强制，不靠调用方自觉。
- 节点接口以 executor 为固有属性，而非每次调用传参。

### D12: 时间映射为纯函数

```
timeline t -> 活动 clip -> clip-local t' = warp(t) -> source pts -> frame select(pts <= t' < pts+dur)
```

warp 需支持 trim、speed、reverse。映射必须是每帧可重算的纯函数，seek/scrub/变速共用同一实现。「选哪一帧」属于 Source 节点职责，解码器只按 pts 取帧。

### D13: 播放与导出统一靠编译源头与节点实现库，运行时为两张图

播放与导出在运行时是两张独立编译的图实例，各自拥有输出汇点与 token 泵，节点构成可按模式不同；「统一」的锚点是同一个编译源头，而不是同一个实例。差异收敛到图的组成与 `TokenPump`/汇点的策略上：

| 维度 | 播放 | 导出 |
| --- | --- | --- |
| 图实例 | 独立编译，末端 PreviewSink | 独立编译，末端 Encode -> Mux |
| 节点构成 | 可按模式裁剪（如省略导出专用节点） | 可含导出专用节点 |
| token 来源 | 实时时钟 `t = n/fps` | 离线 pacer，按输出时间基推进，到达结束点终止 |
| 准入 | 有空槽即发，迟到即丢 | 窗口内允许在途，提交进度决定窗口滑动 |
| 提交顺序 | 完成即上屏 | 必须按 pts 严格递增提交给 muxer |
| 失败语义 | 占位/上一帧掩盖 | 显式失败或声明的跳过策略，不静默 |
| 并发度 | `K = 2..3` | 窗口 `D`，取「硬件解码会话上限」与「内存预算」的较小值 |
| 音频时钟 | 设备回调 + 漂移修正 | 无设备，样本级精确，不做修正 |

- 导出采用 **sink-paced 窗口**：汇点维护 `[n, n+D)` 在途窗口，只允许窗口内 token 在途；第 n 帧提交后窗口滑动并补发一个 token。有序提交因此是结构性保证，不需要额外重排缓冲，背压就是窗口本身。
- 播放采用 **clock-paced 槽位**：`K` 个槽位，超时即丢。
- 两者的共性是「提交进度驱动产出」，因此共用同一套 pump 代码，仅策略对象不同。
- 统一性来源（防行为漂移）：同一个图编译器、同一套节点实现库、同一时间映射纯函数（D12）；确定性契约（D14）保证相同输入与参数轨迹下两张图产出相同的帧序列。
- 节点不得读取 `output_kind` 做分支；模式差异只能表达为编译期的图组成差异与显式声明的质量参数，默认两者一致。
- `AVSyncController` 仅在播放图启用；导出图的时间均由时间线映射直接计算，天然对齐。
- 两图同时活跃（边播边导）时，解码会话与帧池可能争用资源，按 D17 的 (kind, size, format) 池组织协商配额，留待后续 scope 定标。

### D14: 节点确定性契约

统一执行路径的前提是节点行为与调度时序无关，所有节点必须满足：

1. 禁止 latest-wins：不得在解码或缓存层丢弃 token。播放丢帧只允许发生在 pump 层。
2. 缓存必须按时间索引且可精确失效，不得持有「最近一帧」这类无法声明失效范围的缓存。
3. 节点状态可重置：epoch 变更或参数逆向变更后能回到确定状态，不残留历史。
4. 参数变更可重放：同一参数轨迹在播放与导出下必须产生相同帧序列。
5. 副作用只允许发生在汇点：节点不得自行上屏、写文件或触发音频设备。
6. GPU 异步完成必须以 fence 或完成信号提交，不得只依赖命令入队。

带 look-ahead 的算法节点（如防抖：token N 的输出依赖 token N..N+k 的输入）是本契约压力最大的场景：必须以时间索引缓存实现（第 2 条），显式声明输出延迟并接入延迟上报（D9），epoch 取消时按声明范围精确失效缓存；不得退化为「最近一帧」语义。

### D15: Executor 抽象、线程拓扑与状态归属

C++20 协程没有 executor 概念，`await_suspend(handle)` 是唯一的挂接点，因此 executor 的职责就是「接住 handle 并决定在哪继续」：

```cpp
struct Executor {
  virtual ~Executor() = default;
  virtual void post(std::coroutine_handle<> h) = 0;
  virtual bool is_current() const = 0;   // inline 快速路径
};
```

- `Task<T>` 的 `final_suspend` 必须把结果交还给**等待者的 executor**，不能沿用当前线程。平台回调线程只做一次 `post`，协程恢复必须回到节点所属 executor。
- 执行器种类：`InlineExecutor`（测试/已在线程上）、`SerialExecutor`（strand，节点状态归属地，多个可共享一线程）、`ThreadPoolExecutor`（demux/解析/上传准备/颜色 LUT）、`PlatformQueueExecutor`（VideoToolbox callback queue / MediaCodec Handler）、`RenderExecutor`（GPU 提交与 present）、`TimerExecutor`（deadline）。
- 音频线程不是协程执行器：只运行同步 `render()`，禁止 post 协程、禁止等待其他执行器。

线程拓扑：

```
main/UI thread     控制命令入口
control strand     1 线程：Transport、epoch、图重配置、pump
compute pool       N-1 线程：demux/parse/颜色准备/上传
platform decode    K 个事件驱动 callback 队列（不占忙等线程）
render thread      1 线程：GPU 提交 + present
audio thread       1 线程：实时 render
export/mux thread  1 线程：有序提交
```

隔离与同步规则：

- 节点可变状态归属其 strand，只由该 strand 上的协程访问，因此不需要锁。
- 跨节点只传递发布后不可变的对象（帧），引用计数为原子；所有权经槽位/队列转移。
- 禁止持锁跨越 `co_await`；需要互斥时优先收敛为 strand 串行化。
- `epoch` 是唯一跨平面原子状态，只在 await 点读取。
- 协程帧使用按 token 的池化 allocator，稳态零堆分配。
- 不允许异常跨 await 边界（Android 常见 `-fno-exceptions`），统一用错误码/expected。

### D16: actor-lite 的适用边界与可重入规则

不引入通用 actor 框架。actor 语义只在三处使用：`Transport/GraphController`、每轨 `DecodeSession`、`AudioEngine`。

- 形态：服务对象持有 `SerialExecutor&`，公开协程方法首行 `co_await schedule_on(strand_)`；状态只在 strand 上变更。
- **串行不等于互斥**：方法内部若 `co_await` 平台回调，strand 会去执行其他调用，产生与 Swift actor 相同的可重入。因此可重入期间的状态必须放在协程帧局部变量中，跨调用的状态只允许在「不挂起的短临界区」内读写。
- 非重入（运行时拒绝并发进入）会引入 A 等 B、B 等 A 的死锁风险，仅在有明确需要时启用。
- 热路径节点不套 actor：`VideoNode` 这类节点保持无状态、纯组合的协程函数，避免每 token 一次邮箱调度与分配。
- 跨服务调用链需加超时断言（debug 构建），用于暴露环状等待。

### D17: 帧池按载荷形态与尺寸组织，纹理载荷携带元数据结构体

数据面的缓冲基础设施由三层构成（任务 2.7 已落地）：

```cpp
BufferTraits { create, destroy, payload_size }  // 后端铸造/销毁真实载荷
BufferHandle { 侵入式原子引用计数 }              // 拷贝 +1；归零归还所属池
FrameRef     { 只读视图 payload()/as<T>() }     // 发布后不可变（D14/D15）
```

- 帧的真实载荷（GPU 纹理、CVPixelBuffer、AHardwareBuffer、CPU 字节块）由平台后端经 `BufferTraits` 创建与销毁，核心层只持类型擦除指针；最后一个引用释放时缓冲归还所属帧池，归还可在任意线程发生（帧常在创建它的执行器之外销毁）。
- `FrameRef` 的语义是「per-token 结果载体」，不必然是像素：算法节点（如防抖）可输出 warp 矩阵等结构化载荷，复用同一套池化与引用计数机制；载荷类型由建池方与消费方按 (kind) 约定。
- **一个池只服务一种 (载荷形态, 尺寸, 格式)；复用的单位是池，不是池内缓冲。** 不同宽高的纹理物理上无法互用，禁止混池；图编译时按 (kind, size, format) 建池，池生命周期跟随持久拓扑（D3），不逐帧创建。
- **纹理类载荷必须包装为元数据结构体**（native texture + fence + 宽高/格式）：`payload_size` 置 0，几何信息从结构体读取；fence 与纹理放在同一结构体内，复用时一起归还，避免 GPU 完成信号悬空（D14 第 6 条）。CVPixelBuffer 等自带引用计数的平台缓冲，由 traits 内部对接系统池（如 `CVPixelBufferPool`），帧池只复用外层 wrapper。
- `max_retained` 限制池的空闲保留数，超出即真实销毁，内存峰值有界；其与 token 槽位数（D5）的配比（约 K + 占位/上一帧余量）在槽位准入实现（任务 5.3）后定标。

## Risks / Trade-offs

- [视频主时钟与音频设备时钟必然漂移] → 音频重采样微调 + 分级重同步 + 连续失败降级为音频主时钟。
- [byPts 模式需要 demux 预读并与解码链共享缓冲，控制面开始依赖数据面] → 本期不实现，仅在时钟源接口预留；未来实现时把 seek/epoch 语义一并纳入设计。
- [合成必须串行，多轨并行只能提速到合成前] → 接受该上限，优化重点放在解码与色彩转换并行度。
- [丢帧策略若只看 deadline，会让慢轨道长期黑屏] → 结果需区分 missing 与 failed，并提供占位策略而非直接丢整帧。
- [音频 effect 延迟未上报会导致整体音轨滞后] → latency 作为节点接口的一部分强制暴露。
- [导出与播放共用节点实现，节点可能做「最新帧优先」优化而破坏导出确定性] → 节点禁止持有跨 token 的「最新帧」状态，缓存只能按时间索引且可精确失效（D14）。
- [取消路径遗漏槽位归还会造成永久性卡死] → 槽位以 RAII guard 持有，异常与取消路径统一释放。
- [预览与导出的质量参数不一致会导致所见非所得] → 节点零模式分支，质量差异只能作为显式参数且默认一致。
- [导出窗口 D 过大导致解码器会话耗尽或内存峰值超限] → D 取会话上限与内存预算的较小值，解码器按轨道持久化。

## Open Questions

- 播放态 `K` 与「丢帧判定」的默认阈值需要真机性能数据后定标，暂按 `K=3`、超时一帧间隔处理。
- 音频重采样的 k 值、限幅与收敛时间需要听感测试确定，不影响接口设计。
- 转场 alpha 与图层混合参数放在 token 还是节点参数通道，待合成节点设计时确定。
