# MediaFlow Stage 接口与执行语义

本文说明 `Stage` 的接口、执行器归属、结果类型，以及多轨扇出与汇合 `join_tracks` 的契约。图结构与编译见 [flow.md](flow.md)；时间线查询与选帧见 [timeline.md](timeline.md)；协程与执行器基础见 [coroutine_executor.md](coroutine_executor.md)。

源码：

- [stage.hpp](../src/mediaflow/core/runtime/stage.hpp)（`BasicStage<TokenT, Result>` 模板实现）
- [stage_result.hpp](../src/mediaflow/core/runtime/stage_result.hpp)（`StageStatus` / `StageError`）
- [request.hpp](../src/mediaflow/core/runtime/request.hpp)（`TokenContext` / `ClipRequest` / `ScrubHint`）
- [video_stage.hpp](../src/mediaflow/core/runtime/video_stage.hpp) / [video_token.hpp](../src/mediaflow/core/runtime/video_token.hpp) / [video_result.hpp](../src/mediaflow/core/runtime/video_result.hpp)
- [audio_stage.hpp](../src/mediaflow/core/runtime/audio_stage.hpp) / [audio_request.hpp](../src/mediaflow/core/runtime/audio_request.hpp)
- [frame_ref.hpp](../src/mediaflow/core/runtime/frame_ref.hpp) / [layer_sample.hpp](../src/mediaflow/core/runtime/layer_sample.hpp)
- [track_join.hpp](../src/mediaflow/core/runtime/track_join.hpp) / [track_join.cpp](../src/mediaflow/core/runtime/track_join.cpp)

> **架构演进说明（视频 vs 音频）**：视频渲染主链路已迁移至 [render_plan_architecture.md](render_plan_architecture.md) 所述的 `RenderPlan + FrameGraphExecutor + run_on + ClipSessionManager + ClipDecoder` 架构（不再为视频构建静态多轨 `Stage` 链）。`BasicStage` 现将核心的协程取消门/切执行器/耗时打点委托给独立组合子 [run_on.hpp](../src/mediaflow/core/runtime/run_on.hpp)，并继续服务于音频图（`AudioFlow`）、离线导出编码封装（`VideoEncodeStage` / `MuxerStage`）以及终端 `PreviewSinkStage` / `ExportSinkStage`。

> 注：`Stage` 已泛化为模板基类 `BasicStage<TokenT, Result>`，视频链路别名为 `VideoStage`（载荷 `VideoToken` / `VideoResult`），音频链路别名为 `AudioStage`（载荷 `AudioRequest` / `AudioResult`）。下文以通用契约展开说明。

## 1. 定位

`Stage` 是图中的一个持久节点。它同时承担两件事：

1. **控制流向下游**：下游阶段被拉取时，自行决定以什么顺序、是否并行拉取上游。
2. **数据沿返回值向上游回溯**：上游完成的结果作为协程返回值交给下游，不存在节点级输入队列。

`Stage` 对象跨 token 复用，由 `Flow` 独占持有。`execute()` 不转移阶段所有权，也不转移帧所有权；帧通过引用计数的 `FrameRef` 传递。

## 2. 对象关系

```mermaid
graph LR
  F[Flow] -->|拥有| S[Stage]
  S -->|inputs 按连接顺序| U[上游 Stage]
  S -->|产出| R[StageResult]
  R -->|单帧| FR[FrameRef]
  R -->|轨道| LS[LayerSample 0..2]
  LS --> FR2[FrameRef]
  LS --> META[track / clip / layer / alpha / transform]
```

`StageResult` 同时支持两种输出形态：

- 单帧阶段：填 `frame`，`samples` 为空；
- 轨道链末端：填 `samples`（每个样本携带自己的帧与图层元数据），`frame` 通常为空。

两者都合法，消费方按阶段类型约定读取。

## 3. `Stage` 接口

| 接口 | 访问 | 含义 |
| --- | --- | --- |
| `Stage(std::string_view name, Executor& executor)` | public | 绑定名字与所属执行器；执行器必须比阶段活得久 |
| `Task<StageResult> execute(const Token&)` | public，非虚 | 唯一对外执行入口：先切到所属执行器，再调用 `on_execute()`，完成后回到该执行器 |
| `std::string_view name()` | public | 诊断用名字 |
| `Executor& executor()` | public | 所属执行器 |
| `const std::vector<Stage*>& inputs()` | public | 上游列表，顺序等于连接顺序 |
| `Task<StageResult> execute_input(std::size_t, const Token&)` | protected | 拉取第 `index` 个上游，并保证返回后回到本阶段执行器 |
| `Task<StageResult> on_execute(const Token&)` | protected，纯虚 | 派生类实现；从本阶段执行器开始运行 |
| `Stage(const Stage&)` / 拷贝赋值 | 删除 | 阶段不可拷贝，由 `Flow` 独占 |

### 3.1 入口调度、自动取消检查与耗时打点

`BasicStage::execute()` 是固定的模板方法（[stage.hpp](../src/mediaflow/core/runtime/stage.hpp)），其执行治理逻辑现已抽离为独立自由函数组合子 `core::run_on()`（[run_on.hpp](../src/mediaflow/core/runtime/run_on.hpp)），供 `BasicStage`、`ClipDecoder`、`FrameGraphExecutor` 以及 `PreviewSinkStage` / `ExportSinkStage::consume()` 共同复用：

```cpp
// stage.hpp
Task<Result> BasicStage::execute(const TokenT& token) {
  return run_on<Result>(executor_, token, name_, metrics_,
                        [this, &token]() -> Task<Result> { return on_execute(token); });
}

// run_on.hpp
template <class Result, class TokenT, class Fn>
Task<Result> run_on(Executor& executor, const TokenT& token, std::string_view metric_name,
                    const Metrics* metrics, Fn fn) {
  if (token.context.cancelled()) {
    co_return Result::cancelled();
  }

  co_await schedule_on(executor);
  if (token.context.cancelled()) {
    co_return Result::cancelled();
  }

  PhaseTimer wall(metrics);
  Result result = co_await await_on(executor, fn());
  wall.record(WaitPhase::wall, metric_name, token.context);
  if (token.context.cancelled()) {
    co_return Result::cancelled();
  }
  co_return result;
}
```

由此得到几条必须遵守的规则：

- 派生类**不要**在 `on_execute()` 开头再次 `schedule_on(executor_)`，入口已经完成切换；
- 入口、切执行器后与 `on_execute()` 返回后都会自动检查 `token.context.cancelled()`，硬取消时统一短路返回 `Result::cancelled()`；同时通过 `PhaseTimer` 自动向 `Metrics` 打点 `wall` 阶段耗时；
- 长循环或挂起等待（如解码包循环、预取等待、呈现定时等待）内部仍需在关键检查点自行检查 `token.cancelled()`，以便第一时间退出；
- `on_execute()` 开始时、以及每次 `execute_input()` 返回后，都位于本阶段的执行器上；可以安全访问阶段的可变状态；
- `execute()` 是协程，只有被 `co_await` 或顶层驱动时才真正运行；调用它只创建任务，不会立即切线程。

`execute()` 之所以不是虚函数，是为了把「执行器归属 + 硬取消检查 + 耗时打点」收敛在一个地方，派生类只需专注业务处理。

### 3.2 拉取上游

```cpp
Task<Result> BasicStage::execute_input(std::size_t index, const TokenT& token) {
  PhaseTimer upstream(metrics_);
  Result result = co_await await_on(executor_, inputs_[index]->execute(token));
  upstream.record(WaitPhase::upstream, name_, token.context);
  if (token.context.cancelled()) {
    co_return Result::cancelled();
  }
  co_return result;
}
```

- `index` 必须小于 `inputs().size()`，这是阶段实现的契约，不做运行时检查。
- 上游 `execute()` 会自行切换到它自己的执行器；`await_on` 只负责让**本阶段**在上游完成后回到本阶段执行器。
- 需要并行拉取多个上游时，在 `on_execute()` 中用 `when_all_on(executor(), ...)` 组合多个 `execute_input()` 任务。结果的顺序由任务数组顺序决定，与完成顺序无关。

### 3.3 所有权与生命周期

- 阶段由 `Flow` 通过 `std::unique_ptr` 持有；只要阶段未被移出图，地址稳定。
- `execute()` 不接管 token，也不接管输入帧；`const Token&` 只在本次等待期间被引用，调用方必须保证 token 活得足够久（详见 6.4）。
- `StageResult` 中的 `FrameRef` 是引用计数句柄，拷贝即增加引用；最后一个引用释放时缓冲归还所属帧池，与线程无关。
- 阶段不应缓存上游返回的 `FrameRef` 之外的裸载荷指针；需要跨 token 保留时保存 `FrameRef`。

### 3.4 `TokenContext` 与 `VideoToken` 中的字段

`VideoToken` 由公共控制面 `TokenContext` 与视频载荷描述组成，不携带像素帧，`BasicStage::execute()` 只读引用它。

| 字段 | 归属 | 含义 | 在 Stage / 汇合中的用途 |
| --- | --- | --- | --- |
| `id` | `context` | token 序号 | 诊断、汇点保序与关联输出；子 token 保持不变 |
| `epoch` | `context` | 播放/参数代次 | seek 或参数突变后递增；与 `cancel` 配合判定取消 |
| `speed` | `context` | 播放速率 | 传给时间映射与汇点节律计算 |
| `output_kind` | `context` | `playback` / `export_` | 区分播放与离线导出语境（差异主要由不同 Sink 表达） |
| `deadline` | `context` | 本帧 `steady_clock` 截止时间 | 兼容绝对截止时间判定；主时钟节律下可置空 |
| `cancel` | `context` | `CancelView` 双层取消视图 | 零分配无锁检查 `stale()` / `cancelled()` |
| `clock` | `context` | `const IMediaClock*` 主时钟视图 | 供 `PreviewSinkStage` 节律呈现与后半段 `expired_for_playback()` 早停 |
| `late_drop_threshold` | `context` | 严重迟到早停阈值 | 播放态落后超过该阈值时，后半段 Stage（色转/上传/合成）跳过以释槽 |
| `immediate_present` | `context` | 立即呈现标记 | 暂停态单帧刷新（seek）绕过时钟等待与过期丢弃 |
| `timeline_ts` | `VideoToken` | 本次解析的时间线时刻 | 汇点对齐主时钟及无 clip plan 时回退目标 |
| `active_tracks` | `VideoToken` | 本帧参与的轨道列表 | `join_tracks` 据此短路未活动轨道链 |
| `clip_plan` / `clips` | `VideoToken` | 控制面预解析的片段请求列表 | 为真时驱动解码阶段按 `ClipRequest::source_ts` 精准解码 |
| `scrub` | `VideoToken` | `ScrubHint` | 拖动式 seek 的精度与窗口半径提示 |

`join_tracks` 派生子 token 时完整复制 `context` 与公共字段，只把 `active_tracks` 与 `clips` 收窄到单条轨道。

## 4. 结果类型

### 4.1 `VideoResult`（原 `StageResult`）

| 字段 / 工厂 | 含义 |
| --- | --- |
| `status` | `ok` / `missing` / `no_material` / `end_of_stream` / `end_of_file` / `skipped` / `cancelled` / `failed`；默认 `missing` |
| `frame` | 单帧结果，可为空 |
| `samples` | 轨道图层样本，最多 `kMaxLayerSamples = 2` 个 |
| `error` | `StageError`；仅 `failed` 时有意义 |
| `success(FrameRef)` | 构造 `ok` 单帧结果 |
| `success(std::vector<LayerSample>)` | 构造 `ok` 轨道结果；超过 2 个样本时返回 `failed(too_many_samples)` |
| `missing()` / `no_material()` | 缺失帧 / 编辑语义上当前时刻无素材 |
| `end_of_stream()` / `end_of_file()` | 流结束 / 容器文件结束 |
| `skipped()` / `cancelled()` | 播放迟到跳过 / 代次硬取消 |
| `failed(StageError)` | 构造 `failed` 结果 |

`success(std::vector<LayerSample>)` 对样本数做硬上限检查：正常时刻一条轨道一个样本，转场重叠时 A/B 两个样本。超过 2 个属于链内契约破坏，显式失败而不是静默截断，便于在测试与诊断中暴露错误的节点实现。

### 4.2 `FrameRef`

数据面的最小句柄，只暴露只读视图：

| 接口 | 含义 |
| --- | --- |
| `valid()` / `operator bool` | 是否持有有效缓冲 |
| `payload()` / `size()` | 只读载荷与字节数；无效帧返回 `nullptr` / 0 |
| `as<T>()` | 类型化只读访问，`T` 必须与缓冲 traits 一致 |
| `handle()` | 底层 `BufferHandle`，用于零拷贝转发给渲染或编码后端 |
| `reset()` | 释放引用 |

帧一旦发布即不可变。生产者通过帧池取得可变 `BufferHandle`，填充完成后构造 `FrameRef` 下发；下游只能读。这样多个分支可以共享同一帧而无需加锁。

### 4.3 `LayerSample`

| 字段 | 含义 |
| --- | --- |
| `frame` | 该图层的画面 |
| `track` | 轨道标识 |
| `clip` | 片段标识 |
| `layer` | 图层序号；属于 clip，不属于轨道 |
| `alpha` | 混合权重，默认 1.0 |
| `transform` | 归一化几何变换：先缩放后平移，默认恒等 |

一条轨道在一个 token 下最多两个样本：普通时刻一个；转场重叠区间为 A/B 两个。图层属于 clip，因此同一轨道的两个样本可以携带不同 `layer`。

样本顺序**不是**渲染顺序。合成阶段按 `(layer, track, clip_id)` 升序确定全序后再消费；`join_tracks` 与连接顺序只提供稳定迭代顺序和 tie-break。

### 4.4 `StageError`

| 值 | 含义 |
| --- | --- |
| `none` | 无错误 |
| `invalid_flow` | 图结构或汇合前置条件不成立 |
| `too_many_samples` | 轨道结果超过 2 个图层样本 |
| `execution_failed` | 节点运行期执行失败（如解码、色转、上传或渲染错误） |

## 5. 单输入执行时序

```mermaid
sequenceDiagram
  participant D as Driver
  participant F as Flow
  participant S as Stage
  participant U as 上游 Stage
  D->>F: execute(token)
  F->>S: execute(token)
  activate S
  Note over S: schedule_on(executor_)
  S->>S: on_execute(token)
  S->>U: execute_input(0, token)
  activate U
  Note over U: 上游切到自己的执行器
  U-->>S: StageResult
  deactivate U
  Note over S: await_on 回到本阶段执行器
  S-->>F: StageResult
  deactivate S
  F-->>D: StageResult
```

当阶段位于不同执行器时，一次拉取会经历多次线程切换；但无论上游在哪个线程完成，`execute_input()` 返回后本阶段都回到自己的执行器。

## 6. 多轨扇出与 `join_tracks`

### 6.1 接口

```cpp
struct TrackResult {
  TrackId track = 0;
  StageResult result;

  bool ok() const noexcept;
  const std::vector<LayerSample>& samples() const noexcept;
};

Task<std::vector<TrackResult>> join_tracks(Stage& owner,
                                           const std::vector<TrackId>& tracks,
                                           const Token& token);
```

### 6.2 前置条件

- `owner.inputs()` 与 `tracks` 一一对应：`inputs()[i]` 是 `tracks[i]` 的链末端。`FlowCompiler` 按 `TrackId` 升序连接，天然满足。
- 必须在 `owner` 所属执行器上调用；`join_tracks` 自身不调用 `schedule_on`。
- 返回的 `std::vector<TrackResult>` 长度始终等于 `tracks.size()`，顺序与 `tracks` 一致。

### 6.3 语义

1. 按 `tracks` 预填结果，每个元素先置为 `missing`。
2. 检查 `inputs().size() == tracks.size()`；不成立时把所有结果置为 `failed(invalid_flow)` 并返回。
3. 只对**活动轨道**派生任务：`token.active_tracks` 为空表示全部已编译轨道，否则按成员过滤。未活动轨道不执行链，保持 `missing`。
4. 每个活动轨道得到一个子 token：完整复制父 token 的 `id`、`epoch`、`timeline_ts`、`speed`、`output_kind`、`deadline`，只把 `active_tracks` 收窄为当前轨道。这样所有链仍在处理同一帧。
5. 用 `when_all_on(owner.executor(), tasks)` 并发等待全部活动链；结果按任务创建顺序返回，再按下标映射回 `tracks` 位置。完成顺序不影响输出顺序。
6. 单轨失败不会取消其他轨道；全部完成后统一返回，由合成阶段决定占位、上一帧或显式失败策略。

### 6.4 子 token 的生命周期

`Stage::execute()` 以 `const Token&` 持有引用，协程帧里保存的是引用而不是副本。因此 `join_tracks` 在 `when_all_on` 返回前必须让所有子 token 存活：

```cpp
std::vector<Token> sub_tokens;
sub_tokens.reserve(tracks.size());
// push_back 后取得的任务仍引用 sub_tokens.back()
```

实现先 `reserve` 再逐个 `push_back`，避免扩容使已有元素的地址失效。自定义扇出逻辑时也必须遵守同样的规则：**子 token 的生命周期至少覆盖对应任务的完整等待期**。

### 6.5 汇合时序

```mermaid
sequenceDiagram
  participant C as Compositor
  participant J as join_tracks
  participant T0 as 轨道 0 链
  participant T1 as 轨道 1 链
  C->>J: join_tracks(*this, tracks, token)
  Note over J: 校验输入数量，预填 missing
  par 活动轨道并行
    J->>T0: execute(sub_token 0)
  and
    J->>T1: execute(sub_token 1)
  end
  T0-->>J: StageResult（0..2 个样本）
  T1-->>J: StageResult（0..2 个样本）
  Note over J: when_all_on 等待全部完成
  J-->>C: TrackResult 列表（按 tracks 顺序）
  Note over C: 按 (layer, track, clip_id) 全序合成
```

## 7. `ok` / `missing` / `failed` 的处理原则

| 状态 | 典型来源 | 消费方应如何处理 |
| --- | --- | --- |
| `ok` | 正常产出 | 使用 `frame` 或 `samples` |
| `missing` | 该时刻该轨道无素材；轨道未激活 | 视为「本帧没有这一层」，不视为错误；合成器可跳过或使用占位策略 |
| `failed` | 结构错误、样本超限、节点显式失败 | 按阶段语义处理；轨道汇合不应因此丢弃整帧，策略由合成阶段显式定义 |

几个固定约定：

- 单帧阶段的 `samples` 为空；轨道阶段通常不使用 `frame`。消费方应按阶段类型读取，不要同时假设两者都有值。
- `missing` 不是 `failed`。无素材轨道短路是正常路径，尤其在时间线空隙和未激活轨道上会频繁出现。
- 轨道失败隔离由 `TrackResult` 承担：一个轨道失败，其他轨道的结果仍然完整返回。
- `flow.execute()` 在没有输出阶段时返回 `failed(invalid_flow)`；`join_tracks` 在输入数量不匹配时把所有轨道置为 `failed(invalid_flow)`。

## 8. 设计考量与意图

### 8.1 为什么用非虚 `execute()` 包住虚 `on_execute()`

执行器归属是正确性问题，不是每个节点的业务选择。把 `schedule_on` 与 `await_on` 放进唯一入口，派生类无法遗漏；否则每个阶段都要重复同一段调度代码，且很容易在等待上游后忘记回到自己的 strand，导致可变状态被多个线程同时访问。

### 8.2 为什么是拉取模型

拉取让「是否需要上游」由下游决定：合成器可以按需并行拉取所有轨道，也可以短路不需要的分支；缓存、条件执行、错误隔离都在节点内部表达，不需要为每个节点设计队列深度和丢弃策略。

### 8.3 为什么轨道结果是样本列表而不是单帧

转场在时间线上表达为同一轨道的两个片段重叠。若把转场做成独立子链，轨道链结构会随编辑变化；把 A/B 变成同一链的两个样本，链结构保持稳定，转场只影响末端输出数量（design D4）。样本上限固定为 2，避免动态容器在热路径上无界增长。

### 8.4 为什么汇合顺序与完成顺序无关

合成必须是确定性的：同一 token、同一时间线状态下，输出不应依赖哪个解码器先完成。`join_tracks` 先按 `tracks` 建槽位，再按下标回填，因此结果顺序只由拓扑决定。真正决定渲染层级的仍是 `(layer, track, clip_id)` 全序，连接顺序只作 tie-break。

### 8.5 为什么未活动轨道直接返回 `missing`

未激活轨道可能没有素材，也可能是当前未参与合成的轨道（例如被隐藏或未选中）。若仍然执行链，会无谓唤醒解码器、占用会话和槽位，甚至把「无素材」误判为失败。短路为 `missing` 把「不参与本帧」和「执行失败」明确分开。

### 8.6 为什么单轨失败不自动取消整帧

播放路径需要尽量连续：一条轨道失败时，其他轨道往往仍可合成，使用占位或上一帧比整帧黑屏更可接受。把策略留给合成阶段，而不是在汇合层强制丢弃，可以让播放与导出选择不同的失败语义（design D4/D13）。

### 8.7 为什么 `FrameRef` 是只读引用计数

数据面与控制面分离后，token 保持小对象，帧由引用计数管理。帧发布后不可变，多个下游可以共享同一帧而无需拷贝或加锁；最后一个引用释放时归还帧池，归还线程不受限制。这把「背压」留在槽位层，把「内存生命周期」留在引用计数层，两者不混在一起。

## 9. 常见误用

- **在 `on_execute()` 里再次 `schedule_on(executor())`**：多余且会引入额外调度；入口已经切好。
- **绕过 `execute_input()` 直接调用上游 `execute()` 后忘记回到本阶段执行器**：上游完成后当前协程可能仍在上游执行器上，访问本阶段状态会产生数据竞争。
- **用 `execute_input(index)` 时越界**：接口不做检查，`index` 必须来自 `inputs()` 的有效范围。
- **自己扇出时把子 token 放在会扩容的容器里**：任务持有 `const Token&`，容器扩容会使引用悬空；先 `reserve` 或使用稳定地址容器。
- **把 `samples` 的返回顺序当作渲染顺序**：它只是轨道内 A/B 的产出顺序；渲染全序由 `(layer, track, clip_id)` 决定。
- **返回超过 2 个样本**：会被判定为 `failed(too_many_samples)`，属于链内契约破坏，应在节点实现中修复。
- **把 `missing` 当失败并中断合成**：无素材是正常状态；是否占位由合成阶段决定。
- **在错误线程调用 `join_tracks`**：它不会切执行器，必须在 `owner.executor()` 上调用。
- **认为 `execute()` 会转移阶段或帧所有权**：阶段仍由 `Flow` 拥有，帧由引用计数管理。
- **忽略长循环内的 token 取消**：虽然 `BasicStage::execute()` 与 `execute_input()` 会在阶段边界自动检查 `token.context.cancelled()`，但阶段内部的解码循环或长等待仍需在检查点主动判取消。token 槽位由驱动层通过 `TokenAdmission::Slot` 以 RAII 持有，`Stage` 不负责归还。

## 10. 参考实现与测试

- 单输入执行、执行器进入/返回、多输入顺序：[flow_test.cpp](../tests/unit/flow_test.cpp)
- 轨道扇出、活动轨道过滤、并行执行、结果顺序、样本上限：[track_join_test.cpp](../tests/unit/track_join_test.cpp)
- 阶段入口调度、自动取消与耗时打点实现：[stage.hpp](../src/mediaflow/core/runtime/stage.hpp)
- 帧句柄语义与池化：[frame_ref_test.cpp](../tests/unit/frame_ref_test.cpp)、[frame_allocator_test.cpp](../tests/unit/frame_allocator_test.cpp)
