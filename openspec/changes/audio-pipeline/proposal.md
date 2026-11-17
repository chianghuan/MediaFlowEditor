## Why

音频不能复用视频的协程执行路径：渲染是实时回调（禁止挂起/加锁/分配），必须建立独立音频图与自己的阶段实现——demux、解码、重采样、效果、混音、设备输出与离线输出。延迟补偿依赖效果节点强制上报延迟，这些契约需要与音频阶段一起定型。

## What Changes

- 实现 `AudioDemuxStage`（消费共享容器读取器分流出的音频包）与 `AudioDecodeStage`（首版 FFmpeg 解码后端）。
- 实现重采样与声道布局转换阶段（复用容器层的 `SampleConverter`，含平面↔交错边界）。
- 实现变速音频处理：`TimeStretchStage`（变速不变调，音高保持）与倒放；有效速率由时间线映射统一给出，预览与导出共用同一阶段与参数。
- 实现音频基础效果阶段（增益、淡入淡出、限幅）与 `AudioMixStage`（多轨混音）。
- 实现静音（mute / solo）语义：按区间产出等长显式静音，不改拓扑、不改延迟、不 bump epoch。
- 实现设备音频输出阶段与无锁环形缓冲（回调内无锁、无分配、欠载填静音）。
- 实现离线音频输出阶段（预卷与尾部裁剪）。
- 实现延迟聚合（设备 + 效果 + 呈现）。

## Capabilities

### New Capabilities

- `audio-graph-sync`: 本 change 承载其中「音频独立图」「实时渲染契约」「延迟补偿」「导出期音频处理」四块需求（「播放期音画同步」「双图原子刷新」由 playback-sync change 补齐）。

### Modified Capabilities

（无）

## Impact

- 新增音频图各阶段实现与无锁环形缓冲（平台无关核心层，经音频渲染抽象调用设备）。
- 依赖 platform-abstraction（音频渲染接口与延迟契约）、ffmpeg-container（共享 `MultiStreamReader` 的音频分流、`SampleConverter`、FFmpeg 解码后端）、runtime-infra（错误码、生命周期）。
- 被 playback-sync 依赖：延迟聚合结果供 AVSyncController 的呈现时刻对齐；离线输出供导出图装配。
- 被 audio-export 依赖：导出复用本 change 的阶段与静音语义，只在其后接 AAC 编码与封装。
- 音频 effect 的具体算法与参数自动化细节不在范围内，只到基础效果（增益/淡入淡出/限幅）。
