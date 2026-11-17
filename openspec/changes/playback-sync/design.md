## Context

承接原 change「runtime-frame-graph」（已归档，决策编号沿用）：流核心的 pump 只消费「取时间」接口，音频侧已具备延迟上报与重采样微调手段。本 change 落地传输状态、时钟源与音画同步控制。设计决策从原 design.md 拷贝并按本层范围裁剪。

## Goals / Non-Goals

**Goals:**

- `Transport` 是播放头/速率/状态/epoch 的唯一权威；状态切换与 epoch 自增时序正确。
- 固定帧率时钟源按 `1/fps` 节拍产生时刻，任意帧率正确；变速播放推进速度随之变化。
- 音画误差分级修正可收敛；视频时钟失效时降级为音频自由运行。
- seek 时双图在同一 epoch 下原子刷新。

**Non-Goals:**

- 不实现 byPts 时钟源（`SourcePtsClock`），仅预留接口位。
- 不实现音频阶段本身（属 audio-pipeline）。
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

- `AVSyncController` 仅在播放图启用；导出图的时间均由时间线映射直接计算，天然对齐。
- 对齐基准是呈现时刻：`audio_schedule(T) = T - (device_latency + effect_latency)`、`video_present(T) = T - (decode_latency + composite_latency + present_latency)`；延迟聚合由 audio-pipeline 提供。

### D10: epoch 取消与双图原子刷新

- `Transport.epoch` 是唯一权威状态，seek/参数突变时自增。
- **`Transport.speed` 变更属于参数突变**：与 seek 同路径自增 epoch，不得只改目标时间而不刷新两图；音频图在同一次刷新中重置时间伸缩与重采样状态。变速（0.25x～4x）由 audio-pipeline 的 `TimeStretchStage` 承担，MUST NOT 用 D8 的 ±0.3% 重采样微调实现——后者只修正时钟漂移。
- 视频侧：在途 token 在下一个 `co_await` 点检查 epoch 并退出；取消路径必须归还槽位（RAII guard 由流核心保证）。
- 音频侧：render 回调只读原子 epoch，发现变更后填充静音并请求上游重置，不在回调内做重活。
- 两图都必须在同一 epoch 下重建，禁止单边 flush——seek 后不得出现一边已到新位置而另一边仍在旧位置的状态。

### D13 节选: 播放态的时钟角色

- 播放图 token 来源为实时时钟 `t = n/fps`；准入为有空槽即发、迟到即丢；音频时钟为设备回调 + 漂移修正。
- 相邻 token 的发放节奏受输出端呈现节奏约束，不产生无界排队。

## Risks / Trade-offs

- [视频主时钟与音频设备时钟必然漂移] → 音频重采样微调 + 分级重同步 + 连续失败降级为音频主时钟。
- [音频重采样的 k 值、限幅与收敛时间需要听感测试] → 阈值可配置，接口先行，不影响本 change 的结构设计。
- [降级模式与恢复判据不明确会造成来回抖动] → 降级进入/退出使用滞回阈值，恢复后重置 anchor。
- [byPts 预留位若接口形状错误将引入返工] → 仅预留 `peekNextPts()` 形状，不做实现，切换时把 seek/epoch 语义一并纳入设计。

## Open Questions

- 音频重采样的 k 值、限幅与收敛时间需要听感测试确定，不影响接口设计。
