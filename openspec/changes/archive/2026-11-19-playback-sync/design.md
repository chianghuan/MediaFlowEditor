## Context

承接原 change「runtime-frame-graph」（已归档，决策编号沿用）：流核心的 pump 只消费「取时间」接口。本 change 只落地传输状态、固定帧率时钟源与 seek 时双图原子刷新。原设计中的音画同步修正与降级语义已移出：统一时间线时钟（播放用单调墙钟、导出用名义时钟，声卡晶振漂移由音频重采样动态比率吸收）由 `audio-flow` D11 承载，主从切换不再适用。

## Goals / Non-Goals

**Goals:**

- `Transport` 是播放头/速率/状态/epoch 的唯一权威；状态切换与 epoch 自增时序正确。
- 固定帧率时钟源按 `1/fps` 节拍产生时刻，任意帧率正确；变速播放推进速度随之变化。
- seek 时双图在同一 epoch 下原子刷新。

**Non-Goals:**

- 不实现 byPts 时钟源（`SourcePtsClock`），仅预留接口位。
- 不实现音频阶段本身（属 audio-flow）。
- 不实现导出期同步（导出无设备时钟，时间由时间线映射直接计算）。

## Decisions

### D6: 时钟与传输分离，本期只实现 CFR 时钟源

```
Transport { playhead, speed, epoch, state } -> IClockSource -> emit token(timeline_ts)
```

- `FixedIntervalClock`：`t = n / fps`，纯计算，无外部依赖。
- 预留 `SourcePtsClock`（byPts）实现位：需要 `peekNextPts()` 且与 demux 预读缓冲共享，届时时钟源需挂到源节点并引入控制面/数据面耦合；本期不实现。
- driver 只负责「取槽位 → 向 ClockSource 要时间 → 发放 token」，不承担时钟职责。

备选：driver 内置 fps 计时。切换 byPts 时必须改 driver 内部，耦合过深——否决。

### D8: 已废弃——视频主时钟与误差分级（移至 audio-flow D11）

原设计以视频帧呈现时刻为锚：`target(now) = P + (now - M) * speed`，按误差量级分档（`<2ms` 忽略 / `2~100ms` 重采样微调 ±0.3% / `>100ms` 硬重同步 / 连续失败降级为音频自由运行），由 `AVSyncController` 实现。

该决策整体作废：音视频共同以统一时间线时钟为唯一基准（见 `audio-flow` D11）——

- 播放态位置由单调墙钟推进 `pos = (steady_now - anchor) × rate`，视频按 pos 选最近帧、迟到丢帧；音频按 pos 写 ring，晶振漂移由重采样动态比率吸收（±0.3% 上限）。
- 离线态按名义时钟 `pos = ordinal / nominal_rate` 推进，不读墙钟。
- 漂移补偿 MUST NOT 触发 seek、epoch 自增或速率变更；设备热插拔与欠载只影响填充，不改变时间线。

因此 `AVSyncController`、主从切换与降级滞回均不在本 change 实现；`Transport` 仍提供锚点（anchor）与速率，时钟推进公式由 `audio-flow` 兑现。

原「对齐基准是呈现时刻」的延迟公式保留为排期约束：`audio_schedule(T) = T - (device_latency + effect_latency)`、`video_present(T) = T - (decode_latency + composite_latency + present_latency)`；延迟聚合由 audio-flow 提供。

### D10: epoch 取消与双图原子刷新

- `Transport.epoch` 是唯一权威状态，seek/参数突变时自增。
- **`Transport.speed` 变更属于参数突变**：与 seek 同路径自增 epoch，不得只改目标时间而不刷新两图；音频图在同一次刷新中重置时间伸缩与重采样状态。变速（0.25x～4x）由 audio-flow 的 `TimeStretchStage` 承担，MUST NOT 用时钟漂移补偿的重采样动态比率实现——后者只吸收 ppm 级晶振偏差（上限 ±0.3%），且不改变时间线速率。
- 视频侧：在途 token 在下一个 `co_await` 点检查 epoch 并退出；取消路径必须归还槽位（RAII guard 由流核心保证）。
- 音频侧：render 回调只读原子 epoch，发现变更后填充静音并请求上游重置，不在回调内做重活。
- 两图都必须在同一 epoch 下重建，禁止单边 flush——seek 后不得出现一边已到新位置而另一边仍在旧位置的状态。

### D13 节选: 播放态的时钟角色

- 本 change 只实现名义 CFR 时钟 `t = n/fps`；播放态的 token 位置与墙钟推进口径由 `audio-flow` D11 修订，届时时钟源只替换「取时间」实现，不影响 Transport 与 epoch 语义。
- 相邻 token 的发放节奏受输出端呈现节奏约束，不产生无界排队。

## Risks / Trade-offs

- [时钟源与播放态的墙钟推进分居两个 change，接口不对齐会返工] → 本 change 只暴露「按序取时刻」接口，位置到 token 的 Gating 与迟到丢帧在 audio-flow D11 落地时验证；接口形状不变即可替换实现。
- [byPts 预留位若接口形状错误将引入返工] → 仅预留 `peekNextPts()` 形状，不做实现，切换时把 seek/epoch 语义一并纳入设计。

## Open Questions

（无——原「重采样 k 值/限幅/收敛时间需听感测试」随 D8 一并转移至 `audio-flow` D11。）
