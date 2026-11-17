## Context

承接原 change「runtime-frame-graph」（已归档，决策编号沿用）：本 change 落地时间线到源时间的映射层——图编译的「动态解析」一侧。设计决策从原 design.md 拷贝并按本层范围裁剪。

## Goals / Non-Goals

**Goals:**

- 按时刻查询活动轨道与片段，边界时刻（首帧、末帧、片段交界、转场区间）结果正确。
- 时间映射为每帧可重算的纯函数：trim、speed、reverse 全覆盖，seek/scrub/变速共用同一实现。
- 帧选择规则 `pts <= t' < pts + duration` 对可变帧率素材不跳帧、不重复。

**Non-Goals:**

- 不实现运行时图结构本身（属 runtime-stream-core）。
- 不实现 demux 预读/重排与 PTS 探针（byPts 模式的组成部分，本期 Non-Goal）。
- 不含时间线编辑操作与工程文件格式。

## Decisions

### D12: 时间映射为纯函数

```
timeline t -> 活动 clip -> clip-local t' = warp(t) -> source pts -> frame select(pts <= t' < pts+dur)
```

- warp 需支持 trim、speed、reverse。映射必须是每帧可重算的纯函数，seek/scrub/变速共用同一实现。
- warp 的输出同时服务音频：`warp(t)` 给出源时间，音频按其换算源样本区间 `[warp(t0), warp(t1))`；音频侧 MUST NOT 另建一套变速/倒放映射（见 audio-pipeline 的变速语义）。
- 「选哪一帧」属于 Source 节点职责，解码器只按 pts 取帧——映射层只输出 source pts 与活动 clip 集合，不做帧决策。

备选：把 warp 做成有状态的游标（实现快，但 seek/scrub 必须额外重置逻辑且无法保证播放/导出一致）——否决。

### D3 节选: 结构编译与动态解析的边界

```
[Timeline] --结构编译(编辑时增量)--> [Topology: 每轨一条持久链]
                                            Demux -> Decode -> Color -> TrackOut
[Token] --解析(timeline_ts)--> 每轨的 { clip, 源时间, 变换参数 }
```

- 拓扑按轨道持久，本层只负责 token 到达时的动态查询：「该时刻哪些轨道有素材」，无素材轨道返回 empty 结果。
- 转场区间内单轨需要两个 clip：查询结果允许同一轨道返回 A/B 两个 clip 与各自源时间，A/B 子链的构造属流核心职责。

### 帧选择与可变帧率

- 帧选择规则统一为 `pts <= t' < pts + duration`：下闭开区间，边界精确，可变帧率素材按自身 pts 表驱动。
- 映射层对反向播放（reverse + speed）同样成立：warp 先算 clip-local t'，再按同一规则选帧；往返一致性（正向映射再逆向映射回到原时刻）作为正确性判据。

### 帧索引策略（表 / 流式）

- 查询结果必须三态：命中（hit）、确认无帧（absent）、未录制（unknown）。`unknown` 与 `absent` 不得混同，否则 VFR 空隙会被误判成「继续解码」，或反之把未解码区间当成空洞。
- 建表时机按容器能力分两路：
  1. 打开素材预检能低成本取得帧索引（MP4/MOV 已解析的 stts/ctts 等样本表）→ 打开时一次性建表；
  2. 否则默认流式推进：按同一规则顺序匹配，解出的帧在过程中录表，按覆盖段累积；seek 跳段只新增段，不回填未解码区间。
- 随机访问按需触发建表：按帧号定位、逐帧步进、缩略图/时间线预览。表按素材共享，不按 clip 重复构建。
- 倒放在首帧求值前要求该 clip 的源区间 `[min(source_in, source_out), max(source_in, source_out))` 已被覆盖；无法建表时返回明确错误，不得降级为跳帧或静默丢帧。
- 素材 EOF 时把索引标记为完整；完整索引之外的时刻可判定为 absent，未完整索引之外仍是 unknown。
- 帧时间索引与容器 seek 索引不是同一物，二者互补：
  - 本索引是逐帧 `pts + duration`，只回答「该时刻是哪一帧、有没有帧」，不含字节位置；
  - 容器 seek 索引是关键帧（稀疏）及其字节偏移，只回答「从哪里开始解码」；
  - 跳转与倒放先用 seek 索引定位到目标之前的关键帧，再向前解码，帧的选择仍由本索引决定；
  - 关键帧标记、字节偏移、包大小留在 demuxer / `EncodedPacket` 层，不进入核心时间线模型；
  - MP4/MOV 的 `stts` 可同时提供两者所需的时间信息，是「低成本建表」的数据源；但关键帧列表不能直接作为 `FrameIndex` 输入（不满足逐帧严格升序且 `duration > 0`）。

## Risks / Trade-offs

- [纯函数每帧重算的成本] → 映射计算为轻量代数运算，相对解码/合成可忽略；必要时按 clip 缓存查询结果并精确失效（D14 第 2 条）。
- [转场区间返回双 clip 会让上游扇出复杂化] → 复杂度收敛在流核心的 A/B 子链，映射层只如实返回两个活动 clip。
- [可变帧率素材的 pts 表可能巨大] → 表驱动查询用二分；默认流式推进不建全表，仅在容器可低成本提供索引或出现随机访问/倒放需求时按需建表，避免打开长文件时的扫包开销。
