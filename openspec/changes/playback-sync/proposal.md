## Why

流核心的 pump 已就绪、音频图可产出样本，但还缺「谁在什么时刻发 token、音画如何对齐、seek 时两图如何一致刷新」——即传输状态、时钟源与音画同步控制。这是播放体验的最后一层：固定 fps 节拍（CFR）先行，时钟源可替换为后续 byPts 预留扩展点。

## What Changes

- 实现 `Transport`（播放头、速率、状态、epoch）。
- 实现固定帧率时钟源（CFR），时钟源与 driver 解耦、可替换。
- 实现 `AVSyncController` 误差分级修正（忽略 / 重采样微调 / 硬重同步）。
- 实现视频时钟失效时的降级模式（音频自由运行、视频追帧）。

## Capabilities

### New Capabilities

- `playback-clock`: 本 change 承载其中「传输状态」「固定帧率时钟源」「时钟源可替换」三块需求（「seek 取消语义」「截止时间」已由 runtime-stream-core 承载）。
- `audio-graph-sync`: 本 change 承载其中「播放期音画同步」「双图原子刷新」两块需求（其余四块已由 audio-pipeline 承载）。

### Modified Capabilities

（无——两能力均尚未落地主 specs，本 change 与前序 change 共同新建。）

## Impact

- 新增 Transport、固定帧率时钟源、AVSyncController、降级模式实现。
- 依赖 runtime-stream-core（pump 消费时钟接口、epoch 取消）、audio-pipeline（延迟聚合、重采样微调手段）。
- seek 语义横跨两图：epoch 自增由 Transport 权威发起，视频在途 token 取消与音频回调静音遵循同一 epoch。
- byPts 模式（按素材原始 pts 驱动）不在范围内，仅保证时钟源接口能容纳它。
