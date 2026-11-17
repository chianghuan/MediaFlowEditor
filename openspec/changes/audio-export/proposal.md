## Why

导出链目前只有视频：`video-compose-export` 负责视频合成与导出窗口，`ffmpeg-container` 已提供多流 `MuxStage`，`audio-pipeline` 已提供离线音频阶段与静音语义，但「音频编码 + 导出音频支路装配 + 交错策略落地」这一环缺失。没有它，导出产物要么没有音频，要么在图装配时被遗漏；而静音素材在导出时更容易被误处理成「跳过该轨」，导致时长或音轨缺失。

## What Changes

- 新增 `AudioEncodeStage`：首版只使用 FFmpeg 原生 AAC-LC 编码器（LGPL，动态链接），输入为 audio-pipeline 离线输出的交错 float32 样本，输出 `EncodedPacket{kind=audio}` 与 `AudioStreamParams`（含 AudioSpecificConfig）。
- 新增 `AudioExportSink`：离线音频汇点，按样本区间驱动音频图（无设备时钟、无漂移修正），把样本送入编码阶段。
- 导出图装配：视频链与音频链并行推进，压缩包提交到**同一个** `MuxStage`；音频流参数、交错策略在装配时显式给出，不得缺省为「仅视频」。
- 交错策略：默认 `interleave=true`（muxer 按 dts 缓冲交错）；显式配置 `interleave=false` 时按调用方顺序写出（先视频后音频的批量写出）。策略在打开输出时固定。
- 静音导出：全部轨道静音时仍编码静音帧并产出有效音频流；音频总时长与视频一致，静音不得缩短时长或省略音频流。
- 导出口径对齐：单帧音频时长由样本数严格推导（采样率 × 帧样本数），音频 pts 按样本数递增，不依赖设备时钟、不做重采样漂移修正之外的补偿。
- 音频错误段补码：编码失败、参数不支持等（复用音频段 300-399）。
- 明确不新增 HAL 接口：音频编码与容器封装都走 FFmpeg 子树，HAL 只保留设备输出（`IAudioOutput`）。

## Capabilities

### New Capabilities

- `audio-export`: 音频导出链能力，覆盖 AAC-LC 编码阶段、离线音频汇点、音频流封装装配、交错策略选择、静音导出语义，以及与视频导出窗口的时长/顺序契约。

### Modified Capabilities

（无）

## Impact

- **代码**：新增 `src/mediaflow/ffmpeg/audio_encoder.hpp/.cpp`（libavcodec 只出现在 ffmpeg 子树）与 `src/mediaflow/export/audio_encode_stage.*`、`audio_export_sink.*`、导出图装配。
- **依赖**：ffmpeg-container（`MuxStage`、`AudioStreamParams`、`EncodedPacket`、`SampleConverter`）、audio-pipeline（离线输出、静音语义、混音结果）、video-compose-export（导出窗口与汇点契约）、platform-abstraction（封装接口的按流有序与交错选项）。
- **许可证**：FFmpeg 原生 `aac` 编码器属 LGPL，动态链接；不引入 libx264、不启用 GPL 组件。
- **跨层契约**：音频包与视频包使用同一种 `EncodedPacket`，提交到同一 muxer；音频编码产物不经过 HAL，也不产生新的平台差异。
- **装配约束**：导出图默认必须同时挂载音频支路；「仅视频导出」只能作为显式图组成差异表达，不得在节点内按模式分支。
