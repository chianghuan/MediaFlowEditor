## Context

动机见 [proposal.md](./proposal.md)。相关前置能力已由其他 change 定型：

- `ffmpeg-container`：`MultiStreamReader`（共享读取、按流分流）、`MuxStage`（多流封装、按流有序、可选交错）、`EncodedPacket{kind}`、`AudioStreamParams`、`SampleConverter`（平面↔交错）。
- `audio-pipeline`：音频独立图、离线输出（预卷与尾部裁剪）、静音区间语义、延迟聚合。
- `video-compose-export`：导出窗口（sink-paced、按 pts 严格递增）、导出图装配约束。
- `platform-abstraction`：封装接口的按流有序提交与交错选项；音频设备输出 `IAudioOutput`；**不定义音频编码 HAL**。

本 change 只补最后一个环节：把音频图的离线输出编码成 AAC 压缩包，并与视频包一起交给同一个 muxer。

## Goals / Non-Goals

**Goals:**

- 导出产物默认包含与视频时长对齐的音频流；全静音场景也产出有效音频流。
- 音频编码与封装装配有唯一、明确的位置，装配时不会被遗漏。
- 交错与否是显式、可配置的写出策略，且不破坏每流递增契约。

**Non-Goals:**

- 不实现其他音频编码格式（MP3/Opus/FLAC/AC-3 等）；首版只有 AAC-LC。
- 不实现多码率/多音轨输出（只输出一条混音后的主音轨）。
- 不实现响度归一化、限幅等母带级处理（属效果链）。
- 不实现平台音频硬编；不新增 HAL 接口。
- 不实现播放侧音频输出（属 audio-pipeline + platform-abstraction）。

## Decisions

### D1: 编码后端只走 FFmpeg，且位于 `ffmpeg/` 子树

- 首版音频编码使用 FFmpeg 原生 `aac` 编码器（AAC-LC，LGPL），动态链接 `avcodec` + `avutil` + `swresample`。
- 实现落在 `src/mediaflow/ffmpeg/audio_encoder.hpp/.cpp`：`AudioEncoder` 持有 `AVCodecContext`，对外只暴露 `SampleFormat`/`EncodedPacket`/`AudioStreamParams` 等已去 libav 化的类型；`avcodec` 头不外泄。
- 备选：为音频编码定义 `IAudioEncoder` HAL。否决——首版只有一个实现，抽象只增加转发层；且 HAL 的语义是平台后端，FFmpeg 是软件实现，与视频软解 fallback 同属后续迭代的新增接口，不在此处预埋。
- 备选：平台硬编 AAC。否决——iOS/Android 的硬编 AAC 行为差异大（采样率/声道/帧长约束不同），首版不能保证跨平台输出一致。

### D2: AudioEncodeStage 契约

```cpp
struct AudioEncodeConfig {
  std::uint32_t sample_rate = 48000;
  std::uint32_t channel_count = 2;
  std::uint32_t bitrate = 192000;
  SampleFormat input_format = SampleFormat::f32_interleaved;
};

class AudioEncodeStage {
 public:
  core::Status configure(const AudioEncodeConfig& cfg);
  core::Expected<AudioStreamParams> stream_params() const;   // 编码器打开后可得（含 ASC）
  core::Status submit(std::span<const float> samples, std::size_t frames,
                      std::chrono::nanoseconds pts);
  core::Task<core::Expected<core::EncodedPacket>> next_packet();
  core::Status flush();          // 冲出发送延迟内的尾帧
  core::Status reset() noexcept; // seek/epoch 变更：清空编码器状态
  void close() noexcept;
};
```

- **输入是 interleaved float32**：离线 Sink 负责把音频图的 planar 输出经 `SampleConverter` 转成交错，编码阶段不重复做布局转换。
- **pts 由样本数推导**：`pts = 已提交样本数 / sample_rate`，不接受调用方给出的任意 pts，避免与视频时间线出现「同一区间两种时间」。首帧 pts 由导出起点决定，之后严格线性递增。
- **不做内部重排**：编码器按提交顺序输出包；AAC 编码器存在少量发送延迟，`flush` 是唯一冲尾入口（导出结束时调用一次）。
- **`reset` 与 seek 对齐**：epoch 变更时与音频图、共享读取器在同一次 flush 序列内重置，不残留编码器内部帧。
- 帧长：AAC-LC 固定 1024 样本/帧；提交样本数不必是 1024 的整数倍，编码器内部缓存补齐。

### D3: AudioExportSink——离线拉取，不依赖设备时钟

- `AudioExportSink` 按导出窗口的样本区间向音频图请求数据（复用 audio-pipeline 的离线输出阶段），把结果送 `AudioEncodeStage`。
- 无设备时钟、无欠载填静音（欠载只存在于播放路径）；若音频图尚未产出，Sink 以协程挂起等待，不填静音掩盖问题。
- 预卷与尾部裁剪沿用 audio-pipeline 的离线输出：效果延迟通过提前渲染 `effect_latency` 补偿，输出长度与时间线严格一致。
- 尾部不足一个 AAC 帧时，用静音补齐到整帧再编码；输出的容器时长按时间线时长写入，补齐样本不可听、不改变总时长语义。
- 音频 Sink 与视频 Sink 互不驱动：两者由同一个导出窗口按时间推进，不允许「音频等视频解码完成」这类串行化。

### D4: 导出图装配与提交顺序

```
视频链: Demux/Decode/Compose -> VideoEncode -> ┐
                                              ├-> MuxStage(interleave 可选)
音频链: 共享 Reader -> 离线音频图 -> AudioExportSink -> AudioEncodeStage -> ┘
```

- 音频与视频共享同一个 `MultiStreamReader`（audio-pipeline 已定义），导出期同样成立；不允许为导出另开文件句柄。
- 音频包与视频包提交到同一个 `MuxStage`；`MuxStage` 按流校验严格递增，跨流不要求全局有序。
- **默认 `interleave=true`**：两个生产者各自推进，muxer 按 dts 缓冲交错，适合 MP4/MOV 的可寻址输出。
- **`interleave=false`** 时提交顺序由装配层显式编排（先视频全部、后音频全部，或反之），装配层必须保证每流递增；该模式只用于分片/流式或离线批量写出，不作为默认。
- 装配层必须显式传入音频 `AudioStreamParams`；没有音频支路时 `MuxStage` 只建视频流（`video-compose-export` 已声明「仅视频导出」是显式图组成差异）。
- **禁止**在节点内部读取「是否导出音频」做分支：支路缺失只能体现为图组成差异。

### D5: 静音导出语义

- 静音由 audio-pipeline 以「等长显式静音」表达；编码阶段不检测静音、不做「全静音跳过编码」的优化。
- 全部轨道静音时，仍然逐帧编码静音样本，产出一条有效 AAC 音频流；不得省略音频流、不得缩短总时长。
- 静音区间的样本数必须与时间线区间一致，编码后的包数量因此与有声场景一致（同一时长）。
- 理由：省略音频流会让播放器/下游工具看到「无音轨」的产物，与用户选择「静音」而非「删除音轨」的编辑意图不符；也避免导出链路出现按内容分支的非确定性行为。

### D6: 时长与音画对齐口径

- 音频总时长由样本数推导：`duration = total_frames / sample_rate`，与视频时长的差异 MUST 小于一个 AAC 帧（1024 样本）。
- 导出期不做漂移修正（属播放期 playback-sync 的职责）；音画对齐由时间线映射直接保证。
- 导出窗口结束时，音频与视频各自 flush，再统一 `write_trailer`；任一支路失败按显式错误上报，不静默产出半成品。

### D7: 错误与可观测性

- 复用音频段错误码（300-399），新增：`audio_encode_failed`、`audio_encode_config_unsupported`。
- 编码器打开失败、提交样本格式不符、flush 失败均映射为上述错误码，并把 `av_strerror` 文本写入当前 token 的 trace。
- 导出完成时记录：音频总帧数、总时长、编码包数、交错策略，便于比对音视频时长。

## Risks / Trade-offs

- [AAC 编码器发送延迟导致尾帧丢失] → `flush` 为强制收尾步骤，导出窗口结束必须调用；单测以「输入 N 帧 → flush 后总样本数一致」验收。
- [补齐尾帧引入轻微超长] → 容器时长按时间线写入，补齐部分为静音且不改变可听内容；验收以「时长差 < 1 帧」为准。
- [非交错模式下装配层排错顺序] → `MuxStage` 仍按流严格校验，错误立即返回；默认使用交错模式降低装配复杂度。
- [全静音被误优化成省略音轨] → 明确禁止按内容分支，单测覆盖全静音导出仍存在音频流。
- [FFmpeg 版本差异导致 AAC 参数/extradata 形态变化] → 统一经 `AudioStreamParams.extradata` 交付，mux 侧只透传；构建期要求 FFmpeg 5.0+。

## Migration Plan

1. 落 `ffmpeg/audio_encoder` 与单测（编码静音/正弦信号，校验帧数、时长与可解码性）。
2. 落 `AudioEncodeStage` 与单测（pts 由样本数推导、flush 收尾、reset 无残留）。
3. 落 `AudioExportSink` 与单测（无设备时钟、样本区间推进、尾部补齐）。
4. 装配导出图（视频链 + 音频链 + 同一 MuxStage），跑端到端导出用例（含全静音用例）。
5. 与 ffmpeg-container / audio-pipeline / video-compose-export 的接口对齐检查。

回滚：移除音频支路装配即可退回「仅视频导出」；`ffmpeg/audio_encoder` 与两个阶段实现可独立删除，不影响既有视频链。
