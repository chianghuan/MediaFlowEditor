## Context

见 `proposal.md` 的 Why。本 change 依赖 `video-flow` 已落地的 `BasicStage/BasicFlow/BasicFlowCompiler`、`TokenContext`、SourceRuntimeRegistry/SourceGate 和 FlowEpochBarrier，不再复制公共 DAG 或按 TrackId 打开 reader。

核心继续遵循 C++20、平台无关和协程异步 IO/解码；FFmpeg 只进入 `ffmpeg/` 及适配实现，Windows SDK 只进入 Windows 音频后端。音频的实时约束与视频不同：协程图只能在预渲染/离线程运行，设备回调只读无锁缓冲。

## Goals / Non-Goals

**Goals:**

- 以 AudioRequest/AudioResult 建立独立 AudioFlow，与 VideoFlow 共享 Source 和 epoch，而不共享载荷或 Sink。
- 同一阶段库覆盖实时预渲染与离线样本输出，支持变速、倒放、静音和延迟聚合。
- 首个预览切片以有界 PCM 缓存消除倒放与视频的共享游标冲突，并完成真实设备闭环。
- 草稿、PlayerGraph、player 生命周期和诊断形成可执行、可观测的端到端路径。

**Non-Goals:**

- 不实现音画同步的主从切换与误差分级调度（该口径已随 `playback-sync` 归档作废），只提供统一时间线时钟契约、延迟聚合与重采样修正手段。
- 不实现 AAC 编码、MuxStage 或导出交错（属 audio-export）。
- 不实现系统音频解码器、全局倒退播放、超长素材无限缓存或参数自动化框架。
- 不让实时回调执行 DAG、FFmpeg、堆分配、锁、等待或日志。

## Decisions

### D1: AudioFlow 复用公共骨架，独立定义请求、结果和 Sink

```cpp
struct AudioRequest {
  core::TokenContext context;
  SampleRange timeline_range;
  AudioFormat output_format;
  std::vector<AudioClipRequest> clips;
};

struct AudioResult {
  core::StageStatus status;
  AudioBlock samples;  // 图内部 planar float32，边界显式转换
  SampleRange range;
  core::StageError error;
};

using AudioStage = core::BasicStage<AudioRequest, AudioResult>;
using AudioFlowGraph = core::BasicFlow<AudioRequest, AudioResult>;
```

`AudioClipRequest` 携带 ClipId/SourceId、时间线样本区间、warp 后的源样本区间、方向与显式静音标记；`effective_speed = clip_warp_speed × transport_speed` 只用于构建映射，节点不自行读取 Transport.speed。

editor 层 `AudioFlow` 拥有 `AudioFlowCompiler`、音频 TrackRuntime 和 Sink；PlayerGraph 同时持有 VideoFlow 与 AudioFlow，两者注册到同一 FlowEpochBarrier。AudioFlow 不把样本塞入 VideoResult，也不创建 `output_kind=audio` 的视频模式分支。

### D2: 音频阶段链与格式边界

每条音频轨使用持久链：

`AudioSourceStage → AudioDecodeStage → AudioConvertStage → TimeStretchStage → AudioEffectStage`

多轨末端汇入 `AudioMixStage`，之后只按图组成选择实时预渲染 Sink 或离线 Sink。节点跨请求复用，增量编译复用未受影响轨道。

- `AudioSourceStage` 从共享 SourceGate 取音频包，或按显式编译计划读取已准备 PCM 缓存；不自行打开文件。
- `AudioDecodeStage` 使用 FFmpeg 软件后端，输出 planar float32，跨帧复用并在 flush 后 drain/reset 干净。
- `AudioConvertStage` 复用 SampleConverter 完成采样率、声道布局和 planar/interleaved 转换；动态重采样比率可供同步微调。
- `TimeStretchStage` 使用固定窗长/hop 的变速不变调算法，输出样本数由时间线区间决定并上报算法延迟。
- `AudioEffectStage` 首版只含增益、淡入淡出、限幅；参数随请求快照下发，效果延迟可查询。
- `AudioMixStage` 按样本区间对齐多轨，按声明策略防止削波；静音轨仍贡献等长静音。

图内部统一 planar float32；只有实时预渲染末端与离线输出末端转换为 interleaved float32，设备回调不做转换。

### D3: SourceGate 与 epoch barrier 贯穿请求全链路

AudioSourceStage 的 read/seek/flush 全部经 SharedPacketSource/SourceGate，并携带 AudioRequest 的 epoch、SourceId、消费者和逻辑游标。它不能绕过 gate 调 `MultiStreamReader`，也不能在 cache miss 时临时打开文件。

seek/speed 时复用 video-flow 的同一 barrier：旧 AudioRequest 先在入口和结果发布处失效，停顿预渲染；SourceGate 一次定位/刷新后，AudioFlow 重置 demux、decode、converter、time-stretch、effect 和 ring。每个结果发布前再次检查 epoch，防止旧样本在 barrier 后穿透。

仅 mutex 不够：它只能串行访问，不能让已排队旧样本失效。仅 epoch 也不够：它不能阻止 AVFormatContext 数据竞争，二者必须同时存在。

### D4: 实时设备回调只读 SPSC 环形缓冲

实时路径由预渲染线程执行 AudioFlow，将 interleaved float32 写入 `SpscAudioRingBuffer`；设备回调只读 ring、处理部分拷贝、欠载填静音并更新原子统计。

- 缓冲深度按设备延迟加调度抖动余量配置，水位驱动预渲染，不在回调内唤醒并等待协程。
- epoch 以原子量发布；回调发现不一致时填静音，清 ring/reset 由控制面完成。
- 预渲染侧允许协程挂起和分配，但分配尽量发生在图构建或块扩容边界；回调侧严格无锁、无分配。
- 离线 Sink 没有设备时钟和欠载概念，输入未就绪时等待协程或返回显式错误，不填静音冒充完成。

不让设备回调直接执行 `AudioFlow::execute()`：即使节点接口同步化，IO/解码抖动仍会迫使回调等待，违背实时约束。

### D5: 统一 warp、时间伸缩与显式静音

`map_audio_warp_range()` 把时间线样本区间映射为源样本区间；正向为 `[warp(t0), warp(t1))`，反向交换消费方向但缓存存储始终正向。2 倍速素材占 5 秒时间线时输出 5 秒、消耗 10 秒源样本。

默认 TimeStretch 保持音高；重采样变调仅是显式图参数，播放与导出都读取同一参数。speed 突变经新 epoch 清空插值历史；片间或源区间不连续也重置 TimeStretch，避免跨片段拖尾。

mute/solo 是请求中的时间线区间语义：被静音轨可跳过解码/效果优化，但混音必须补等长静音，不换拓扑、不改延迟、不 bump epoch。所有轨静音时仍输出等长有效静音样本供离线编码。

### D6: 倒放采用正向解码 + 有界 PCM 缓存，禁止播放期反向 seek

首个端到端切片在停播 compile/prepare 阶段：

1. 协商设备格式并检查所有音频 clip 的 Source、区间与总缓存预算（默认 256 MiB）。
2. 经既有 SourceGate 正向 seek/read/decode/drain，按 PCM 时间戳精确裁剪源区间并保存 planar float32。
3. 新缓存完整成功后才原子替换旧缓存；任一路径失败都清理部分新缓存、复位 Source 本地消费者并返回错误。
4. 播放期 AudioSourceStage 只读缓存；reverse 通过 warp 和块内反序实现，TimeStretch 窗按块边界重叠对齐。

缓存覆盖首版正放与倒放短切片，保证播放期该路径容器读取为零。通用正向流式 AudioFlow 仍可通过 SourceGate 工作；若后续需要长倒放流式窗口，另开 change，不静默超出预算或重开 reader。

### D7: 播放与离线双 Sink 共享阶段，延迟在呈现时刻对齐

实时 Sink 和离线 Sink 只在最末端分叉，上游 demux/decode/convert/time-stretch/effect/mix 完全共用。节点不读取 Sink 类型做分支；相同输入和参数轨迹必须产生相同样本（设备欠载填充除外）。

`AudioLatencyAggregator` 聚合设备、效果和呈现延迟：

`audio_schedule(T) = T - (device_latency + effect_latency)`

`T` 取自统一时间线时钟（D11），按呈现时刻对齐。

离线路径按效果延迟预卷并裁剪尾部，保证输出总长度不变。漂移的测量与重采样执行在本 change（D11）；不再采用误差分级修正或主从降级。

### D8: 草稿分流与 PlayerGraph/player 生命周期

DraftLoader 让音频 clip 与轨道类型进入统一 Timeline；PlayerContent 保存轨道类型表。VideoFlow 只接收视频轨，AudioFlow 只接收音频轨，两者按 SourceId 从同一 Registry 获取 SourceRuntime。

`MediaFlowEditor::attach_surface` 与 player 创建链允许注入可选 `IAudioOutput*`；未注入时维持纯视频。含音频且注入设备后，PlayerGraph 装配 AudioFlow 并在 driver 控制面处理：

- play/resume：从当前 Transport 锚点清超前样本、预填再启动设备；resume 不伪造 seek epoch。
- tick：按水位推进 10–20ms 块，片段边界切分，部分写 ring 保留余量。
- seek/speed：调用统一 epoch barrier，两图完成后重新预填。
- set_volume/set_mute：通过 driver command 修改后续请求参数，不重建图或缓存。
- stop/shutdown：先停止生产和设备、join 平台线程，再释放 AudioFlow、SourceRuntime 和 VideoFlow。

### D9: Windows WASAPI 后端只作为可替换设备注入

新增独立 `platform/windows_audio` target，以 PIMPL 实现 `IAudioOutput`。设备线程拥有 COM/WASAPI 对象，采用 shared-mode、event-driven render loop；open/start/stop/close 的控制等待只在控制线程，回调按 padding 请求样本并调用无锁 fill。

公共头不包含 Windows SDK；core/editor/pipeline 不出现 WASAPI 条件编译。iOS/Android 后续可在同一抽象注入 AVAudioEngine 或 AAudio/Oboe。默认设备、格式协商或启动失败返回真实错误，禁止以持续静音伪装成功。

### D10: 自动验证以真实媒体和设备统计为证据

开发预览可生成约 4 秒 H.264/AAC 测试 MP4，草稿前后各 4 秒引用同一 asset，第二段 reverse=true。测试音只用于生成媒体，不能直接注入 AudioOutputStage。

自动模式覆盖 DraftLoader、SourceRegistry、正向解码缓存、正放/倒放、TimeStretch、混音、ring 和 WASAPI，输出缓存字节、解码/push/nonzero/reverse、播放期容器读取、underrun、设备回调和错误统计。成功要求设备已启动、关键计数大于零且无错误；统计不代替人工听感。

### D11: 统一时间线时钟——播放用墙钟，导出用名义时钟

时间基准只有一个：`Transport` 的时间线位置。音频不是时间权威，显示刷新也不是。

- **播放态**：`pos = (steady_now - anchor) × rate`，锚点在 play/resume/seek 时重置，暂停冻结；`rate` 只由用户变速改变。
- **离线态**：`pos = ordinal / nominal_rate`，按样本或帧序号解析推进，不读墙钟、不做漂移修正。
- **视频**：按 pos 选择最接近的帧，迟到则丢帧；VSync 只决定“何时画”，不定义时间。
- **音频**：按 pos 计算所需样本区间并写入 ring；设备回调仍只读 ring（D4 不变）。
- **漂移**：声卡晶振与墙钟的 ppm 偏差由 `AudioConvertStage` 的动态比率（libswresample compensation）吸收，修正幅度上限 ±0.3%，MUST NOT 触发 seek、epoch 递增或 Transport 速率变更；偏差由 ring 水位长期趋势估计。
- **设备失效**：时间线继续推进，音频按欠载填静音，视频不受影响。

本条取代 `playback-sync` D8 的“视频主时钟”口径。该 change 已归档：其 D8 标注为废弃、`AVSyncController` 与主从降级移出范围，`Transport` 只保留锚点与速率供本条兑现。

## Risks / Trade-offs

- [共享 Source 多游标切换导致 IO 放大] → 继承 SourceGate lease 和事务指标；首个缓存切片避免播放期倒放切换，不以第二 reader 掩盖问题。
- [有界缓存无法覆盖长素材] → 默认 256 MiB 硬预算并在装配期明确失败；旧内容不受部分新缓存污染。
- [实时与离线共用效果产生行为漂移] → 同阶段、同参数轨迹、同一样本区间测试逐样本比对。
- [TimeStretch 引入延迟或块边界伪影] → 固定窗长/hop、强制延迟上报、正反向参考信号与块边界连续性回归。
- [旧 epoch 样本穿透 barrier] → 请求、入队、结果发布和设备读取均检查代次；barrier 完成后才重新预填。
- [预渲染水位不足造成欠载] → 预填设备延迟加抖动余量，区分冷启动/稳态欠载；回调不阻塞补偿。
- [WASAPI 生命周期导致退出回调悬挂] → 设备线程统一拥有平台对象，close 唤醒并 join 后才释放上游资源。
- [静音被误实现为跳轨] → 等长显式静音进入混音和离线输出，验证全静音仍有时长正确的样本流。
- [固定时钟与旧“视频主时钟”口径冲突] → 已由 D11 明确取代；`playback-sync` 的 D8、需求与任务已回收并归档，两 change 的时钟口径一致。

## Migration Plan

1. 完成并验证 `video-flow`，在其 Basic*、SourceGate 和 barrier 上添加 AudioRequest/AudioResult/AudioFlow 骨架。
2. 按 source/decode/convert/time-stretch/effect/mix 顺序实现阶段，再接实时 ring、离线 Sink 和延迟聚合；每步运行对应单测。
3. 修改草稿轨道类型和 PlayerGraph 双图装配，先以 Mock 设备验证 Source/epoch/生命周期，再接缓存倒放路径。
4. 增加 Windows WASAPI 后端和真实 MP4 自动纵切片，完成全量回归与平台扫描。
5. `playback-sync` 已归档（Transport/CFR 时钟可用），`audio-export` 随后接入编码与封装，不在本 change 内提前实现其职责。回退时移除音频设备注入可保持纯视频运行，但含音频且声明需要输出的失败不得静默降级。
