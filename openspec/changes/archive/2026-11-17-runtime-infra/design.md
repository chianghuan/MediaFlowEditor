## Context

承接原 change「runtime-frame-graph」（已归档至 openspec/changes/archive/，design 决策编号沿用原文）：协程运行库、Executor 家族、帧池与 `FrameRef` 已实现（任务 2.1–2.7）。本 change 补齐运行时剩余基础设施：token 准入、错误/追踪、能力注册、生命周期。设计决策从原 design.md 拷贝并按本层范围裁剪。

## Goals / Non-Goals

**Goals:**

- 槽位/窗口准入作为唯一流控手段，内存上界有保证，取消路径不泄漏槽位。
- 错误统一用错误码/expected 表达，禁止异常跨越 await 边界；token 级日志可串起完整调用链。
- 能力查询与后端工厂注册：上层不依赖具体平台后端，未注册能力给出明确错误。
- 模块生命周期：prepare 资源预热（幂等）与关停顺序（拒绝新任务 → 排空 → 回收执行器）。

**Non-Goals:**

- 不实现流模型、token pump、节点图（属 runtime-stream-core）。
- 不定义任何平台后端的具体实现（属 platform-abstraction 与后续平台 change）。
- 不含时钟与音画同步（属 playback-sync）。

## Decisions

### D11: 协程与 Executor 亲和

- 平台异步回调通过 awaiter 的 `await_suspend` 桥接，恢复时绑定节点所属 executor（解码队列 / 渲染线程）。
- 渲染节点必须切回渲染 executor 后才能提交 GPU 命令，接口层强制，不靠调用方自觉。
- 节点接口以 executor 为固有属性，而非每次调用传参。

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

### D14 节选: 与基础设施相关的确定性纪律

- 槽位以 RAII guard 持有，异常与取消路径统一释放；取消路径遗漏槽位归还属于缺陷而非优化项。
- `epoch` 是唯一跨平面原子状态；准入控制必须支持按 epoch 批量失效在途 token 并归还槽位。
- 副作用只允许发生在汇点；本层提供的日志/追踪不算副作用，但不得在错误路径上分配内存（错误路径可能在关停期运行）。

### 错误码与 token 级追踪

- 结果类型统一为错误码/expected：`expected<T, ErrorCode>`；错误码分层（基础设施 / 解码 / 渲染 / 音频 / 同步），映射可观测的失败原因。
- token 携带追踪上下文（epoch、track、时间戳、请求序号），日志按 token 串链：一次请求从发放到提交可检索完整调用链。
- 日志/追踪写入不得阻塞执行路径：按执行器策略缓冲或旁路。

### 能力查询与后端工厂注册

- 平台差异只能通过能力查询暴露，禁止散落的 `#ifdef`（项目 config.yaml 约束）。
- 后端实现以工厂注册：核心层按能力 key 查找工厂，创建后端实例；未注册能力返回明确错误码，不得崩溃。
- 能力查询覆盖：解码器格式支持、渲染器特性、音频设备参数、编码器能力等；查询结果在图编译期使用，不在 token 热路径查询。

### 模块生命周期（prepare 预热与关停顺序）

- prepare 阶段做资源预热：解码器实例、纹理池、LUT、音频链路的预分配；预热必须幂等（重复 prepare 不重复分配、不重置状态）。
- 关停顺序固定：先拒绝新任务（pump/准入停止发放）→ 排空在途任务并归还槽位 → 回收执行器（strand 先于线程池，平台队列最后）。
- 关停时不得有挂起任务泄漏：所有协程在回收执行器前被驱动至完成或取消。
- 生命周期状态机与 `epoch` 联动：epoch 变更后的重建请求在 prepare 未完成时排队等待。

## Risks / Trade-offs

- [错误路径禁止分配内存会增加实现复杂度] → 只对错误构造路径约束，正常路径照常；错误码用轻量枚举+字符串常量。
- [追踪串链如果做全量记录会产生开销] → 按 token 采样/分级开关，接口先行，默认低开销。
- [关停顺序若被上层绕过会死锁] → 关停接口封装为单入口函数，内部固定顺序，不暴露中间状态。
