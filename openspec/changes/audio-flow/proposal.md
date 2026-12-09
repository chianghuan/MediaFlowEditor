## Why

音频需要与视频共享时间线、Source 和 Transport epoch，但设备回调不能继承视频的帧结果或阻塞式执行语义；此前音频阶段规划与预览纵切片分离，也导致共享读取器、倒放和生命周期契约重复。基于 `video-flow` 的公共骨架建立独立 `AudioFlow`，才能用同一套音频阶段覆盖实时播放与离线导出，并真正打通草稿到设备的媒体音频。

## What Changes

- 新增独立 `AudioFlow` 与类型化 `AudioRequest/AudioResult`：请求按时间线样本区间推进，复用公共 DAG、Executor、取消、指标与增量编译骨架，不复用 `VideoResult` 的帧/图层载荷。
- 实现音频解复用、软件解码、重采样与声道转换、时间伸缩、基础效果、多轨混音、显式静音、延迟聚合及实时/离线输出；图内部使用 planar float32，设备与离线边界使用 interleaved float32。
- 音视频通过 `video-flow` 的 SourceRuntimeRegistry/SourceGate 共用每个 SourceId 的唯一读取器；seek 与 speed 突变经同一 epoch barrier 停顿并复位两图，禁止用一把 mutex 代替代次失效。
- 容器始终正向读取；倒放按 warp 反向消费有界 PCM 缓存并做块内反序与时间伸缩，不以全局负播放头或播放中反向 seek 实现。首个端到端切片在停播装配期准备缓存并执行预算检查。
- 将音频 clip 纳入统一 Timeline 并按轨道类型分流；在 PlayerGraph 中装配 AudioFlow，接通 play/pause/resume/seek/stop、音量、静音和销毁生命周期。
- 新增可替换的 Windows 默认设备 WASAPI 后端与自动正放/倒放预览验证；核心/editor 只依赖 `IAudioOutput`，不包含 Windows SDK，iOS/Android 可注入各自后端。
- 播放与导出复用相同阶段、时间映射和参数轨迹；本 change 提供离线样本汇点，AAC-LC 编码、MuxStage 与交错仍由 `audio-export` 完成。
- 统一时间线时钟：播放按单调墙钟推进、导出按名义时钟推进，音视频均以该位置为唯一时间基准；声卡晶振漂移由音频重采样动态比率吸收，不以 seek、改速率或丢帧修正。

## Capabilities

### New Capabilities

- `preview-audio-output`: 定义草稿媒体音频到 PlayerGraph/AudioFlow 与真实设备的端到端装配、缓存、控制生命周期、平台隔离和可观测验证。

### Modified Capabilities

- `audio-graph-sync`: 在既有「双图原子刷新」之上新增独立 AudioFlow、实时回调边界、共享读取、变速/倒放、静音、延迟补偿、统一时间线时钟与离线音频处理。
- `nle-draft-model`: 音频片段从「只解析、不进入时间线」改为保留轨道类型并进入统一 Timeline，由 VideoFlow/AudioFlow 分流。
- `desktop-preview`: Windows 预览从仅视频扩展为默认设备音频输出，并增加真实 AAC 正放/倒放素材、非交互运行与机器可读统计。

## Impact

- **依赖顺序**：必须先完成 `video-flow`；复用其类型化骨架、SourceGate 与 epoch barrier。`playback-sync`（已归档）提供的 Transport 与 CFR 时钟源按本 change 的统一时间线口径使用，并消费音频漂移测量与重采样手段；`audio-export` 在离线 AudioFlow 后接编码与封装。
- **代码范围**：新增 `audio/` 或 `pipeline/` 的音频阶段与无锁环形缓冲、editor/player 音频装配、草稿轨道分流、Windows 音频平台后端及相应测试；不恢复已回滚的旧 `audio-pipeline` 实现。
- **跨平台约束**：所有公共核心接口使用 C++20 且平台无关；IO/解码协程只运行在预渲染/离线程，实时设备回调不挂起、不锁、不分配。FFmpeg 与 Windows SDK 分别限制在对应实现子树。
- **兼容与验证**：未注入音频设备时保留纯视频行为；含音频但装配失败必须显式报错。首版验收为单 MP4、单视频轨+单音频轨、前半正放后半倒放、Windows 默认设备，超长缓存与全局倒退播放不在范围内。
