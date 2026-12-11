# MediaFlow Scrub：拖动式 Seek 的取消、解码与上屏策略

本文说明播放器拖动进度条（scrub）时的运行时策略：哪些在途帧应该继续、哪些必须作废、解码器如何选择顺序解码或跳关键帧、以及汇点如何决定上屏。阅读前建议先了解 [render_plan_architecture.md](render_plan_architecture.md) 的视频渲染管线与 [timeline.md](timeline.md) 的时间映射。

源码：

- [cancel_view.hpp](../src/mediaflow/core/runtime/cancel_view.hpp)：token 携带的双层取消判据
- [epoch_source.hpp](../src/mediaflow/core/runtime/epoch_source.hpp) / [epoch_source.cpp](../src/mediaflow/core/runtime/epoch_source.cpp)：代次权威状态与 scrub/settle/cancel 操作
- [request.hpp](../src/mediaflow/core/runtime/request.hpp) / [video_token.hpp](../src/mediaflow/core/runtime/video_token.hpp)：`TokenContext` / `VideoToken` 的代次快照与 `stale()` / `cancelled()`
- [keyframe_index.hpp](../src/mediaflow/core/runtime/keyframe_index.hpp) / [keyframe_index.cpp](../src/mediaflow/core/runtime/keyframe_index.cpp)：关键帧索引
- [scrub_planner.hpp](../src/mediaflow/pipeline/scrub_planner.hpp) / [scrub_planner.cpp](../src/mediaflow/pipeline/scrub_planner.cpp)：解码策略（顺序续解 / 关键帧跳转 / supersede）
- 规划中：`ScrubController`、`PreviewSink` 的 scrub/final 模式接入（当前 `ClipDecoder` 已内置 `ScrubPlanner` 策略与关键帧模式，`PreviewSink` 已实现播放态主时钟节律呈现与暂停态 `immediate_present` 刷新）

## 1. 定位与范围

scrub 与普通播放 seek 是两种不同的产品语义：

| 场景 | 对旧帧的期望 | 对最终落点的期望 |
| --- | --- | --- |
| 普通播放 seek | 旧帧立即作废，避免闪回 | 精确解码到目标时刻 |
| 拖动中 | 已解出的中间帧尽量上屏 | 不要求精确，窗口内可用即可 |
| 松手（settle） | 取消中间过程帧 | 尽快显示最终落点帧 |

因此不能用一个“seek 就取消一切”的判据覆盖所有情况。本文把取消拆成两个阈值，并把“选哪一帧”从取消逻辑中分离出来，交给解码策略。

## 2. 双层取消：stale 与 cancelled

### 2.1 两个阈值

`CancelView` 持有两个会话级原子量：

| 阈值 | 含义 | 判据 | 阶段行为 |
| --- | --- | --- | --- |
| `current` | 最新目标代次 | `epoch < current` → `stale` | 软过期：可以继续跑，允许上屏 |
| `floor` | 硬取消下限 | `epoch < floor` → `cancelled` | 必须停止工作，不得输出 |

`VideoToken` 通过 `TokenContext` 保存发放时的 `epoch` 快照，只做两次原子比较，不持锁、不分配：

```cpp
bool TokenContext::stale() const noexcept { return cancel.stale(epoch); }
bool TokenContext::cancelled() const noexcept { return cancel.cancelled(epoch); }
bool VideoToken::stale() const noexcept { return context.stale(); }
bool VideoToken::cancelled() const noexcept { return context.cancelled(); }
```

代次单调递增，旧 token 不会复活；`CancelView` 只保存指向 `EpochSource` 内部原子量的指针，生命周期必须覆盖所有 token 与管线。

### 2.2 操作与语义

| 操作 | `current` | `floor` | 准入 | 用途 |
| --- | --- | --- | --- | --- |
| `advance()` | +1 | 不变 | 不失效 | 拖动中更新目标：旧帧变 stale，但继续执行 |
| `seek()` | +1 | 追到新 current | 失效旧槽位 | 普通播放 seek：旧帧立即作废 |
| `settle()` | 不变 | 追到 current | 失效更旧槽位 | 松手：取消中间帧，保留最终落点帧 |
| `cancel_before(e)` | 不变 | 单调抬到 `e` | 失效更旧槽位 | 容量压力驱逐最旧代次、停止会话 |

关键点：

- `settle()` **不推进代次**。已经以当前代次发出的最终落点 token 必须继续有效；若再 advance 一次，会把唯一想显示的帧取消掉。
- `seek()` 先推进代次再抬高 `floor`：并发取得的旧代次 token 一定落入 `epoch < next` 的范围，新代次 token 因 `epoch == next` 不会被误伤。
- `floor` 单调，较小的阈值不会让已取消的代次重新生效。

### 2.3 三种运行状态

```mermaid
stateDiagram-v2
  [*] --> Playback
  Playback --> Scrub: 用户按下拖动
  Scrub --> Scrub: advance()\n旧帧 stale、继续解码
  Scrub --> Settle: 松手 / 去抖超时
  Settle --> Playback: cancel_before(current)\n发出最终帧
  Playback --> Playback: 普通 seek\nseek() 硬取消旧帧
```

## 3. scrub 请求：从“精确 PTS”到“落点 + 精度”

UI 下发的 PTS 由界面计算，不一定均匀，也不保证落在 I 帧上。token 需要显式表达本次请求的精度，而不是让解码器猜：

```cpp
enum class SeekAccuracy {
  exact,       // 播放 / 导出 / 慢速拖动：解码到目标
  keyframe,    // 快速拖动：只要求目标前最近的关键帧
};

struct ScrubHint {
  bool active = false;                     // false = 普通播放 / 导出的精确请求
  SeekAccuracy accuracy = SeekAccuracy::exact;
  std::int64_t direction = 1;              // +1 前，-1 后
  // 落点半径（前后对称）：|actual - target| <= tolerance 的帧都可采纳，最小 1ms。
  std::chrono::nanoseconds tolerance = kMinTolerance;
  std::chrono::nanoseconds effective_tolerance() const noexcept;  // 下限钳制到 1ms
};
```

`Token` 增加 `ScrubHint scrub`。这样：

- 节点不需要根据 `output_kind` 或全局模式分支，请求本身就是完整的；
- 汇点用 `effective_tolerance()` 判断实际帧是否可接受：`|actual_ts - target| <= tolerance`，前后两侧都算数；
- `tolerance` 低于 1ms（含 0）一律按 1ms 处理，避免时间基换算误差把窗口收成 0 导致落点全被拒；
- 导出永远使用 `exact`，不会继承 scrub 的近似语义；
- 轨道结果需要透传实际帧 PTS（`LayerSample.source_ts`），供控制器与观测使用。

## 4. 关键帧索引

快速拖动必须“一次跳到目标前最近 I 帧”，不能从当前位置顺序解过多个 GOP。demux 层为每轨建立只读索引：

```cpp
class KeyframeIndex {
 public:
  std::optional<Keyframe> at_or_before(std::chrono::nanoseconds pts) const;
  std::optional<Keyframe> first_after(std::chrono::nanoseconds pts) const;
};
```

- 统一使用 `at_or_before(target)`：不越过用户落点，前进和后退都安全。
- 跨过多少个 GOP 都只付一次 seek 成本。
- 没有索引（流式/直播）时退化为顺序解码，并显式标记 `exact` 不可满足。

## 5. 解码阶段：顺序续解 vs 跳关键帧

选择本身是纯策略，与解码器、容器、线程无关：它只读 token（含实时取消视图）、源时间目标和关键帧索引，输出「从哪开始、是否 flush、最多解几帧」以及每帧之后的动作。这部分由 `pipeline/scrub_planner.hpp` 的 `ScrubPlanner` 实现，可在没有真解码器的前提下单独验证：

```cpp
ScrubPlan plan(const Token&, std::chrono::nanoseconds target,
               const KeyframeIndex&) const;
ScrubVerdict on_frame(const Token&, const ScrubPlan&,
                      std::chrono::nanoseconds decoded_pts,
                      std::size_t decoded_frames) const noexcept;
```

`ScrubDecodeStage` 只是执行者：按 `plan.flush` 决定是否 reset 解码器，按 `plan.start_pts` 定位包源，循环提交并取帧，把 `on_frame` 的返回值映射为「继续 / 返回当前帧 / 返回上一帧 / 预算用尽返回当前帧 / 取消」。因此执行器需要同时持有当前帧与上一帧（`stop_and_return_previous` 时丢弃当前帧）。demux 与 decoder 接口定型后再落地该阶段。

```mermaid
flowchart TD
  A[收到 scrub token] --> B{direction < 0?}
  B -->|是| K[跳到 target 前关键帧]
  B -->|否| C{target 在当前位置前方<br/>且（同一 GOP 或帧数 <= forward_budget）?}
  C -->|是| S[不 flush，继续顺序解码]
  C -->|否| K
  K --> D[flush + 从关键帧重提交]
  D --> Q{accuracy?}
  Q -->|keyframe| E[返回关键帧]
  Q -->|exact| F[前向解到 target 或预算上限]
  S --> F
  F --> G{落在 target 上？}
  G -->|是| H[返回当前帧]
  G -->|越过| I[返回上一帧]
  G -->|预算用尽| J[返回当前帧并标记降级]
```

四条规则：

1. **慢速不 flush**：同一 GOP 或相邻小范围内继续 `submit_packet` + `retrieve`，避免每个拖动事件都重置解码器。这是“解码性能最好、上屏帧数最多”的来源。同一 GOP 内续解严格优于 seek（seek 也要从同一关键帧解起），因此不受 `max_forward_frames` 约束；跨 GOP 时才用距离上限判断。
2. **跳转不等于关键帧精度**：方向后退或「跨 GOP 且距离过远」都会 flush 并从 `keyframe.pts` 重新提交，但只有 `keyframe` 精度在解出第一帧时收尾；`exact` 必须继续前向解到目标，否则后退请求会被静默降级成关键帧精度。
3. **落点取 at_or_before**：当前帧 PTS 越过目标时返回上一帧（`stop_and_return_previous`），保证显示的是包含目标时刻的那一帧，而不是偏后一帧。目标落在首个关键帧之前时起点已越过目标，只能返回当前帧并标记 `accuracy_degraded`。
4. **精度可降级**：`exact` 允许解到预算上限；预算用尽仍未命中时以 `budget_exhausted` 返回当前帧，与“命中目标”区分，由结果标记降级。实际 PTS 上报后由汇点按 `tolerance` 判断。

解码器仍遵守“一个 token 进、一个帧出”，只是返回帧由本次请求的精度契约定义。`video_decoder.hpp` 的“不得内部丢帧”约束需要补一条：`keyframe` 精度返回目标前关键帧、`exact` 越过目标时返回上一帧，都属于契约内行为，不是内部丢帧。

## 6. Scrub 控制器

`ScrubController` 把 UI 事件转换为 token，并决定慢速/快速模式：

- 速度用**到达时间**估计，不假设 PTS 序列均匀：
  `v = EWMA(|Δpts| / Δwall)`，忽略明显的指针跳变。
- 阈值与实测解码吞吐 `D` 挂钩，而不是固定值：
  - `v > 0.8D` → 快速模式；
  - `v < 0.4D` → 慢速模式；
  - 距离超过 `max_forward_gop` 或方向变为后退 → 立即快速模式。
- 滞回 + 最短驻留（约 50ms），避免阈值附近反复 seek。
- 停手（pointer-up 或约 100ms 去抖）→ 最终目标使用 `exact`，进入 settle。

拖动过程中只保留最新目标，不补发所有中间目标；旧目标只在“已经启动”的意义上保留。

## 7. 上屏策略

### 7.1 可接受窗口

- 慢速：`tolerance = min(2 帧, 相邻事件位移的一半)`；
- 快速：`tolerance = 一个 GOP`（返回目标前关键帧）；
- 汇点只接受 `|actual_ts - target| <= effective_tolerance()` 的帧，前后对称：5ms 表示早 5ms 与晚 5ms 都接纳；
- 任何模式下 tolerance 不低于 1ms（`ScrubHint::kMinTolerance`），避免零窗口因时间基换算误差拒掉全部落点。

### 7.2 单调游标

拖动中不同代次的帧可能乱序完成。汇点用 `(epoch, id)` 做单调判据，而不是 PTS：

```text
可展示 =
  !token.cancelled()
  且 (token.epoch, token.id) > (last_presented_epoch, last_presented_id)
```

后退拖动时 PTS 递减是正常现象，因此不能用 PTS 单调。旧代次帧晚到会被丢弃，不会把画面拉回去。

### 7.3 模式

| 模式 | deadline | 接受范围 | 用途 |
| --- | --- | --- | --- |
| `playback` | 生效，迟到跳过 | `epoch == current` | 正常播放 |
| `scrub` | 忽略 | 窗口内且单调更新 | 拖动中尽量上屏 |
| `final` | 忽略 | `epoch == current` | 松手后的最终帧，必须上屏 |

### 7.4 已解出但被 supersede 的帧

拖动中旧 token 变 stale 后，解码阶段在包/帧边界检查 `token.stale()`：

1. 停止继续向旧目标解码；
2. 把当前已解出的最佳帧返回（若满足旧请求的窗口）；
3. 新目标 token 从当前解码位置继续，能不清 flush 就不清。

这样同时满足“旧帧尽量上屏”和“不让旧目标占死解码器”。硬取消（settle、停止、驱逐）则直接 `cancelled`，不返回帧。

## 8. settle 时序

```mermaid
sequenceDiagram
  participant UI
  participant C as ScrubController
  participant E as EpochSource
  participant A as TokenAdmission
  participant S as PreviewSink

  UI->>C: pointer-up / 去抖超时
  alt 最终落点与最后目标不同
    C->>E: advance() → E_final
  end
  C->>E: settle()
  E->>A: cancel_before(E_final)
  A-->>E: 归还中间代次槽位
  C->>C: issue_now(T_final, E_final)
  C->>S: mode = final
  Note over S: 只接受 epoch == E_final
```

两个必须遵守的细节：

1. 最终目标未变时不要 advance，否则会取消唯一想显示的帧；
2. 先失效中间槽位再发最终 token，确保最终帧立即拿到容量。

## 9. 契约与确定性

- 导出不使用 `keyframe` 精度与 tolerance；导出仍是精确、单代次、有序提交。
- scrub 的输出允许“窗口内任一帧”，因此不承诺逐帧确定性；但同一事件序列与同一关键帧索引必须给出同一窗口内的结果，保证可复现。
- 快速模式允许落后一个 GOP；慢速模式要求最终落点精确到帧。
- 硬取消路径必须在下一个检查点返回，不能丢弃协程；`when_all` 依赖每个分支正常完成。

## 10. 观测指标

建议随 5.10 的可观测性钩子一起采集：

| 指标 | 用途 |
| --- | --- |
| `scrub_requests` | 拖动频率 |
| `sequential_decodes` / `keyframe_seeks` | 模式分布是否合理 |
| `superseded_decodes` | 旧目标被新目标取代的次数 |
| `avg_landing_drift` | 实际帧与目标 PTS 的平均偏差 |
| `presented_frames_per_sec` | 拖动中的实际上屏帧率 |
| `evictions` | 容量压力下驱逐最旧代次的次数 |

## 11. 实施状态与拆分

| 项 | 状态 |
| --- | --- |
| `CancelView` 双层阈值、`TokenContext` / `VideoToken::stale()/cancelled()` | 已实现 |
| `EpochSource::advance / seek / settle / cancel_before` | 已实现 |
| 单元测试：软过期继续执行、settle 保留最终帧、按阈值驱逐 | 已实现 |
| `SeekAccuracy` / `ScrubHint` 与 `VideoToken::scrub` | 已实现 |
| `KeyframeIndex`（排序去重、`at_or_before` / `first_after` / `nearest`） | 已实现 |
| `ScrubPlanner`（顺序 / 关键帧决策、帧预算、落点回退、supersede 收尾） | 已实现 |
| `Metrics` 分阶段耗时打点基础设施 | 已实现 |
| 结果携带 `source_ts` | 待实现 |
| `ClipDecoder` 内置 Scrub 解码与关键帧模式 | 已实现 |
| `ScrubController`（速度估计、滞回、settle 触发） | 待实现 |
| `PreviewSink` scrub/final 模式与单调游标 | 待实现 |
| Scrub 专用观测指标 | 待随 `ScrubController` 接入 |
