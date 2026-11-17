## Why

运行时图与各阶段实现都需要回答「时间线时刻 t 上有哪些素材、对应源内何处」——这是 token 到动态解析的桥梁。把按时刻查询活动轨道/片段与时间映射纯函数先独立落地，流核心（runtime-stream-core）与视频阶段才能直接消费；同时变速、seek、scrub 必须共用同一映射实现，避免各处各写一套。

## What Changes

- 实现按时刻查询活动轨道与片段的时间线查询接口（含转场区间双 clip 语义）。
- 实现时间映射纯函数：trim、speed、reverse（timeline t → clip-local t' → source pts）。
- 实现帧选择规则：`pts <= t' < pts + duration`，正确处理可变帧率素材。

## Capabilities

### New Capabilities

（无——时间映射为纯函数层，其行为经 runtime-stream-core 的 token 解析路径对外可观测；本层以纯函数单测验证。）

### Modified Capabilities

（无）

## Impact

- 新增时间线查询与时间映射模块（平台无关核心层）。
- 影响时间线模块：需要提供按时间查询活动片段与轨道的数据基础。
- 被 runtime-stream-core（token 解析）、video-decode-pipeline（源 pts 取帧）、audio-pipeline（样本区间映射）依赖。
