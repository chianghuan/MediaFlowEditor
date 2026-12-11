# MediaFlow Timeline：时间线、时间映射与帧选择

本文说明时间线模型、时间映射（`warp` / `unwarp`）、活动片段查询，以及帧索引 `FrameIndex` 与选帧游标 `FrameCursor`。视频每帧微 DAG 架构见 [render_plan_architecture.md](render_plan_architecture.md)，音视频双管线协同见 [audio_video_pipeline.md](audio_video_pipeline.md)。

源码：

- [timeline.hpp](../src/mediaflow/core/timeline/timeline.hpp) / [timeline.cpp](../src/mediaflow/core/timeline/timeline.cpp)
- [frame_table.hpp](../src/mediaflow/core/timeline/frame_table.hpp) / [frame_table.cpp](../src/mediaflow/core/timeline/frame_table.cpp)
- [frame_cursor.hpp](../src/mediaflow/core/timeline/frame_cursor.hpp) / [frame_cursor.cpp](../src/mediaflow/core/timeline/frame_cursor.cpp)
- [clock_source.hpp](../src/mediaflow/core/runtime/clock_source.hpp)

## 1. 定位与分层边界

时间线相关代码分成三层，职责严格分开：

```mermaid
graph LR
  subgraph Control["控制面"]
    TK[Token.timeline_ts] --> TLQ[Timeline 查询]
  end
  subgraph Mapping["映射层（纯函数）"]
    TLQ --> AC[ActiveClip + warp]
  end
  subgraph Source["Source 阶段职责"]
    AC --> FC[FrameCursor.select]
    FC -->|needs_decode| DEC[解码下一帧]
    DEC -->|push pts/duration| FC
    FC -->|needs_table| IDX[建表 / seek]
    FC -->|hit / absent| OUT[产出帧或 missing]
  end
```

| 层 | 回答的问题 | 不负责 |
| --- | --- | --- |
| `Timeline` / `Clip` / `warp` | 该时刻哪些片段活动？对应的源时刻是多少？ | 选哪一帧、怎么解码、帧从哪来 |
| `FrameIndex` | 某源时刻是哪一帧？该时刻有没有帧？是否已录制？ | 解释 trim/speed、容器字节定位 |
| `FrameCursor` | 当前解码位置能否直接满足查询，还是需要继续解码/建表？ | 真正执行解码、seek 或建表 |

关键边界：**映射层只输出源时刻，不做帧选择**。Source 阶段拿到 `source_ts` 后，用 `FrameCursor` 决定命中、无帧、继续解码或需要索引。容器层的关键帧索引（含字节偏移）是另一套东西，只在 `needs_table` 或 seek 时使用。

## 2. `Clip` 数据模型

| 字段 | 含义 | 约束 |
| --- | --- | --- |
| `id` | 片段标识 | 时间线内唯一由调用方保证 |
| `track` | 轨道标识 | 决定链归属与查询分组 |
| `source` | 素材来源标识 | 同一轨道相邻片段可引用不同来源，由链内会话切换 |
| `layer` | 图层序号 | 合成顺序按 `(layer, track, clip_id)` 升序 |
| `timeline_start` | 片段在时间线上的起点（含） | 必须 `>= 0` |
| `source_in` | 时间线起点对应的源时刻 | 与 `source_out` 不能相等 |
| `source_out` | 时间线终点对应的源时刻（不含） | 方向必须与 `reversed` 一致 |
| `speed` | 播放速率 | 必须 `> 0` |
| `reversed` | 是否倒放 | 为真时要求 `source_out < source_in` |
| `volume` | 音频增益 | 默认 `1.0F`（视频轨默认产出伴随音频）；设为 `0` 表示静音且不构建伴随音轨 |
| `fade_in` / `fade_out` | 音频淡入/淡出时长 | 时间线时长（纳秒），`0` 表示无淡入淡出 |
| `offline` | 素材离线标记 | 加载期打开失败时置 `true`：保留时间线总时长但不产生素材请求、不装配轨道链 |

片段**不存储** `end` 或时长，而是由源区间和速率推导。这避免「trim、speed、end」三者不一致；编辑 trim 或调速后，终点自动随之变化。

### 2.1 派生量

| 函数 | 定义 | 说明 |
| --- | --- | --- |
| `source_rate(clip)` | `reversed ? -speed : +speed` | 带符号源速率；倒放为负 |
| `clip_duration(clip)` | `round(|source_out - source_in| / speed)` | 纳秒四舍五入；`speed <= 0` 时为 0 |
| `clip_end(clip)` | `timeline_start + clip_duration(clip)` | 时间线上的终点（不含） |
| `warp(clip, t)` | `source_in + round((t - timeline_start) * source_rate)` | 时间线时刻 -> 源时刻 |
| `unwarp(clip, s)` | `timeline_start + round((s - source_in) / source_rate)` | 源时刻 -> 时间线时刻 |

`warp` / `unwarp` 是纯函数，不读取状态、不裁剪区间。对区间外的时刻允许外插，方便调用方自己处理边界；活动区间的判定由 `Timeline::query` 负责。由于时长与映射都按纳秒舍入，不要依赖 `warp(clip_end(clip))` 与 `source_out` 的逐纳秒精确相等；以查询区间和帧选择规则为准。

`unwarp` 在速率为 0 时返回 `timeline_start`。正常通过 `Timeline::add_clip` 的片段不会出现 0 速率；该分支只用于防御手工构造的数据。

### 2.2 区间语义

- 所有时间区间都是**下闭开** `[start, end)`。
- 相邻片段在交界处只有后一个片段活动。
- 转场通过「同一轨道的片段区间重叠」表达；重叠区间查询返回两个活动片段（A/B），不引入单独的转场对象。
- 倒放时 `source_out < source_in`，`warp` 从 `source_in` 向 `source_out` 递减，但时间线区间仍然是正向的 `[timeline_start, clip_end)`。

## 3. `Timeline` 接口

| 接口 | 含义 |
| --- | --- |
| `Status add_clip(Clip)` | 校验并添加片段；保持 `clips()` 按 `(timeline_start, id)` 升序 |
| `const std::vector<Clip>& clips()` | 全部片段，按时间线起点升序 |
| `Timestamp duration()` | 所有片段终点的最大值；空时间线为 0 |
| `std::vector<TrackQuery> query(Timestamp)` | 该时刻所有活动轨道，按 `TrackId` 升序；无活动轨道的轨道不返回 |
| `TrackQuery query_track(TrackId, Timestamp)` | 指定轨道在该时刻的活动片段；无素材时 `clips` 为空 |

### 3.1 `add_clip` 校验

以下情况返回 `invalid_argument`，且不修改时间线：

- `speed <= 0`；
- `timeline_start < 0`；
- `source_in == source_out`；
- 方向与 `reversed` 矛盾：正向（`source_out > source_in`）却标记 `reversed`，或倒放（`source_out < source_in`）却未标记。

添加后使用稳定排序，排序键为 `(timeline_start, id)`。相同起点的片段顺序由 `id` 决定，保证查询顺序稳定。

### 3.2 查询结果

```cpp
struct ActiveClip {
  const Clip* clip;
  Timestamp source_ts;  // 已由 warp 换算
};

struct TrackQuery {
  TrackId track;
  std::vector<ActiveClip> clips;  // 转场重叠时为两个，按时间线起点升序
};
```

- `ActiveClip::clip` 指向时间线内部存储，**在下一次 `add_clip()` 之前有效**。`add_clip` 可能触发容器重排，因此不要把该指针跨编辑保存。
- 同一轨道的两个活动片段按 `timeline_start` 升序排列，即 A/B 顺序。
- `query_track` 即使轨道不存在或此刻无素材，也返回 `track` 为请求值的空结果；调用方按轨道直接消费即可，不需要区分这两种情况。

当前实现中 `query` 遍历全部片段并按轨道分组，`query_track` 利用全局起点有序性提前结束。查询成本随片段数线性增长；这是编辑规模的合理选择，尚未引入区间索引。热路径若需要更高频率查询，应由上层按 clip 缓存结果并精确失效，而不是在本层增加隐式状态。

### 3.3 查询示例

```text
轨道 1：clip 1 [0, 2s) 源 [0, 2s)
         clip 2 [2s, 4s) 源 [5s, 7s)

query(0s)    -> 轨道 1: clip 1, source_ts = 0s
query(2s)    -> 轨道 1: clip 2, source_ts = 5s   // 交界处只有后一个
query(3s)    -> 轨道 1: clip 2, source_ts = 6s
query(4s)    -> 空
```

转场示例：

```text
轨道 2：clip A [0, 3s)
         clip B [2s, 5s)

query(2.5s)  -> 轨道 2: [A(source 2.5s), B(source 0.5s)]
```

## 4. 帧选择：`FrameIndex` 与 `select_frame`

### 4.1 选择规则

统一规则为 `pts <= source_ts < pts + duration`：

- 二分查找最后一个 `pts <= source_ts` 的帧；
- 若该帧 `duration <= 0`，或 `source_ts` 已到达 `pts + duration`，返回 `kNoFrame`；
- 精确落在某帧 `pts` 上时选中该帧，不选中前一帧；
- 输入帧表必须按 `pts` 严格升序。

VFR 素材按自身 pts 表驱动。若两帧之间存在空隙，空隙内的时刻没有匹配帧，返回 `kNoFrame`。

### 4.2 三态查询

```cpp
enum class FrameLookup { hit, absent, unknown };
```

| 状态 | 含义 | 调用方动作 |
| --- | --- | --- |
| `hit` | 命中，`index` 有效 | 直接使用该帧 |
| `absent` | 已确认该时刻无帧（VFR 空隙、表尾之后、完整索引之外） | 产出 `missing` 或按素材结束处理，不要继续解码 |
| `unknown` | 该区间尚未录制 | 继续解码，或先建表/seek |

`absent` 与 `unknown` 必须严格区分：把 `unknown` 当 `absent` 会提前判定素材结束；把 `absent` 当 `unknown` 会在 VFR 空隙里无限等待下一帧。

### 4.3 `FrameIndex` 接口

| 接口 | 含义 |
| --- | --- |
| `static Expected<FrameIndex> from_entries(std::vector<FrameEntry>, bool complete)` | 一次性导入；校验 `pts` 严格升序、`duration > 0` |
| `void append(pts, duration)` | 流式追加一帧；`duration = 0` 表示未知，由下一帧或 `mark_complete` 补全 |
| `void mark_complete(last_duration = 0)` | 标记素材 EOF；可补全最后一帧时长 |
| `FrameLookupResult lookup(source_ts)` | 三态查询 |
| `bool covers(source_ts)` | 该时刻是否可判定（落在覆盖段内或索引已完整） |
| `bool covers_span(begin, end)` | 整个区间是否全部可判定 |
| `entries()` / `coverage()` / `complete()` | 只读访问 |

建表分两路：

1. **一次性导入**：容器能低成本给出完整逐帧索引时（如已解析的 MP4/MOV 样本表），直接构造 `FrameIndex`。导入后从首帧起点到末帧终点视为一个覆盖段，段内 VFR 空隙是 `absent`。
2. **流式推进**：默认路径。解出一帧就 `append` 一次；若时长未知，等下一帧到达时自动补全为 `pts` 差。覆盖区间按段累积，seek 跳段只新增段，不回填未解码区间。

流式追加的规则：

- `pts <= 最后一帧 pts` 视为重复或回退帧，直接忽略；seek 回放不会破坏已录索引。
- 索引已 `complete` 后 `append` 无效。
- 最后一帧时长未知时，该帧不覆盖任何区间；它在 `lookup` 中仍是 `unknown`，直到补全或 `mark_complete`。
- `mark_complete` 标记索引完整，并可在提供 `last_duration` 时补全末帧；若末帧时长始终未知且没有传入 `last_duration`，该帧仍然不可命中。

`lookup` 在覆盖段之外返回 `complete ? absent : unknown`；在覆盖段内先选帧，若没有匹配帧则为 `absent`。实现还会拒绝「借用覆盖段之前帧」的情况：若选中的帧起点早于当前覆盖段起点，同样返回 `absent`。

### 4.4 帧时间索引与容器 seek 索引

两者互补，不能互相替代：

| 索引 | 内容 | 回答 |
| --- | --- | --- |
| `FrameIndex` | 逐帧 `pts + duration` | 该时刻是哪一帧、有没有帧 |
| 容器 seek 索引 | 关键帧 + 字节偏移 | 从哪里开始解码 |

跳转与倒放先用容器 seek 索引定位到目标之前的关键帧，再向前解码；最终选哪一帧仍由 `FrameIndex` 决定。关键帧列表不能直接作为 `FrameIndex` 输入，因为它不满足逐帧严格升序且 `duration > 0`。

## 5. `FrameCursor`：流式选帧

`FrameCursor` 把一个「当前解码位置」与可选的共享 `FrameIndex` 组合起来，回答「现在能不能满足查询」。

| 接口 | 含义 |
| --- | --- |
| `FrameCursor(FrameIndex* = nullptr)` | 绑定共享索引；索引可为空，此时只维护当前帧 |
| `FrameSelectResult select(source_ts, reverse = false)` | 查询选帧状态 |
| `void push(pts, duration = 0)` | 送入一帧；同时录制到索引（若有） |
| `void end_of_stream(last_duration = 0)` | 素材结束；补全末帧并标记索引完整 |
| `void reset()` | 清空当前帧；索引中已录制的部分保留 |
| `has_current()` / `current()` | 当前帧状态 |

### 5.1 `select` 决策

```mermaid
flowchart TD
  A[select t, reverse] --> B{reverse 且未覆盖?}
  B -->|是| C[needs_table]
  B -->|否| D{绑定了 FrameIndex?}
  D -->|是| E{index.lookup t}
  E -->|hit| F[hit + index]
  E -->|absent| G[absent]
  E -->|unknown| H{有当前帧?}
  D -->|否| H
  H -->|否| I[needs_decode]
  H -->|是| J{t 早于当前帧 pts?}
  J -->|是| C
  J -->|否| K{当前帧 duration 已知?}
  K -->|否| L{t == 当前帧 pts?}
  L -->|是| M[hit]
  L -->|否| I
  K -->|是| N{t 落在 pts + duration 内?}
  N -->|是| O[hit]
  N -->|否| I
```

四种结果的用途：

| 结果 | 含义 | 调用方动作 |
| --- | --- | --- |
| `hit` | 已可确定命中；通过索引命中时 `index` 有效，通过当前帧命中时为 `kNoFrame` | 产出对应帧 |
| `absent` | 已确认无帧 | 产出 `missing` 或结束 |
| `needs_decode` | 目标在当前帧之后，需要继续解码 | 解码下一帧后 `push` 并重试 |
| `needs_table` | 目标早于当前解码位置，或倒放未覆盖 | 建表或 seek 到目标之前再推进 |

### 5.2 倒放约束

倒放不能靠「向前解码直到超过目标」实现。`select(t, reverse = true)` 在目标未被索引覆盖时直接返回 `needs_table`，要求调用方先建表或 seek。这是显式约束，不允许降级为静默跳帧。

### 5.3 `reset` 与 seek

`reset()` 只清空当前帧，不清空索引。seek 或 epoch 变更后调用它，已录制区间仍可被 `select` 命中，避免重新扫描同一段素材。索引完整时，表尾之后的时刻返回 `absent`，而不是 `needs_table`。

## 6. 与 token、时钟和图的配合

```mermaid
sequenceDiagram
  participant P as TokenPump
  participant S as ClipDecoder
  participant TL as Timeline
  participant FC as FrameCursor
  P->>S: token(timeline_ts, epoch, speed, ...)
  S->>TL: query_track(track, timeline_ts)
  TL->>TL: warp(clip, timeline_ts)
  TL-->>S: ActiveClip 0..2（含 source_ts）
  alt 无活动片段
    S-->>P: VideoResult::missing()
  else 有活动片段
    S->>FC: select(source_ts, reverse)
    alt hit
      FC-->>S: hit
      S-->>P: VideoResult::success(frame)
    else needs_decode
      FC-->>S: needs_decode
      S->>S: 解码下一帧
      S->>FC: push(pts, duration)
      S->>FC: 重试 select
    else needs_table
      FC-->>S: needs_table
      S->>S: 建表或 seek 到目标之前
    else absent
      FC-->>S: absent
      S-->>P: VideoResult::missing()
    end
  end
```

职责边界：

- `TokenPump` 负责按 `TokenAdmission` 空槽背压发放 `VideoToken`（帧时间戳由 `FixedIntervalClock` 按 `t(n) = floor(n * den * 1e9 / num)` 独立取整计算）；消费端呈现节律由 `PreviewSink` 对齐 `IMediaClock`（`PlaybackClock`）控制。
- `Timeline` 不产生 token，也不关心播放、导出、epoch 或槽位；所有函数都是同步纯计算（`add_clip` 除外）。
- `CachedRenderPlanBuilder` 每帧查询 `Timeline` 生成纯数据 `RenderPlan`（内含各活动片段的 `source_ts`），并由 `FrameGraphExecutor` 驱动求值。
- 音频侧同样使用 `warp` 换算源样本区间 `[warp(t0), warp(t1))`，不得另建一套变速/倒放映射。
- 取消、deadline 与槽位归还在解码与下游节点处理；本层不感知取消。

## 7. 设计考量与意图

### 7.1 为什么映射是纯函数

seek、scrub、变速、倒放共用同一套时间映射。若把 `warp` 做成有状态游标，每种交互都要额外重置逻辑，播放与导出也容易出现行为差异。纯函数每帧重算，成本是轻量代数运算，相对解码与合成可忽略（design D12）。

### 7.2 为什么区间是下闭开

片段交界处必须只有后一个片段活动，否则同一时刻会返回两个本应首尾相接的片段，导致重复出帧。下闭开让「前一帧的终点」与「后一帧的起点」是同一时刻，并且只有后者匹配。

### 7.3 为什么用重叠表达转场

引入独立转场对象会让时间线模型、查询和图编译都多一种实体，还要处理转场的 trim、速率和来源。用同轨片段重叠表达，查询自然返回 A/B 两个活动片段，链结构不变，转场只影响末端样本数量（design D3/D4）。

### 7.4 为什么片段不存 `end`

`end = start + |source_out - source_in| / speed`。如果同时存 `end`，编辑 trim、调速或倒放时必须同步更新多个字段，任何漏改都会让时间线自相矛盾。只存源区间和速率，所有派生量按需计算。

### 7.5 为什么查询是三态

VFR 素材存在真实空隙，流式解码又存在「尚未录制」区间。两者在数值上都表现为「没有匹配帧」，但处理方式相反：前者应停止等待，后者应继续解码。三态把「确认无帧」和「未知」分开，避免死等或提前结束（timeline-mapping design）。

### 7.6 为什么覆盖区间按段累积

播放通常顺序推进，只需边走边录；seek 会跳过中间区间。按段累积可以只记录真正解过的区间，不要求回填空洞，也不把跳过的区间误标为 `absent`。倒放或随机访问需要完整覆盖时，再显式建表。

### 7.7 为什么帧索引与容器 seek 索引分开

帧索引只关心时间与帧的对应关系，不携带字节偏移，因此可以被多个 clip 共享；容器 seek 索引关心从哪里开始解码，属于 demux 层。把两者混在一个结构里会让核心时间线模型依赖容器格式。

## 8. 常见误用

- **把 `Timeline::query` 的返回值当帧选择结果**：它只给出活动片段和源时刻；选帧必须经过 `FrameCursor`/`FrameIndex`。
- **跨 `add_clip()` 保存 `ActiveClip::clip` 指针**：容器可能重排，指针失效。
- **假设 `warp` 会裁剪到 trim 区间**：它允许外插；区间判断应使用 `query` 的 `[start, end)` 规则。
- **把 `unknown` 当 `absent`**：会提前结束素材；反之把 `absent` 当 `unknown` 会在 VFR 空隙里无限解码等待。
- **用关键帧列表构造 `FrameIndex`**：不满足逐帧严格升序和 `duration > 0`，构造会失败。
- **期待 `append` 接受回退帧**：`pts` 不大于最后一帧时会被忽略，这是保护索引不被 seek 回放破坏。
- **末帧时长未知就 `mark_complete()`**：索引会标记完整，但末帧仍不可命中；需要时传入 `last_duration`。
- **倒放时没有提前建表**：`select(reverse = true)` 会返回 `needs_table`，必须显式处理。
- **把 `reset()` 当清空索引**：它只清当前帧；索引保留是刻意设计，用于 seek 后复用。
- **在 `add_clip` 中使用不一致的 `reversed` 与源区间方向**：会被拒绝；构造数据时要保证 `source_out < source_in` 才设置 `reversed`。
- **把 `FrameIndex` 按 clip 各建一份**：设计上按素材共享；重复建表浪费内存与扫描时间。

## 9. 参考实现与测试

- trim、speed、reverse、往返一致性、交界与转场查询、时长与非法片段：[timeline_test.cpp](../tests/unit/timeline_test.cpp)
- 二分选帧、VFR 空隙、三态、流式追加、覆盖段、回退帧忽略：[frame_table_test.cpp](../tests/unit/frame_table_test.cpp)
- 流式推进、倒放覆盖要求、索引录制、EOF、reset：[frame_cursor_test.cpp](../tests/unit/frame_cursor_test.cpp)
- 固定帧率时钟与边界选帧：[token_pump_test.cpp](../tests/unit/token_pump_test.cpp)、[clock_source.hpp](../src/mediaflow/core/runtime/clock_source.hpp)
