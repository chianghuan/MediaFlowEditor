## Context

承接原 change「runtime-frame-graph」（已归档，决策编号沿用）：协程库/执行器/帧池与基础设施（token 准入、错误码、能力工厂）由前序 change 提供。本 change 落地平台抽象接口层——只定义接口与 mock 后端，不实现真机后端。设计决策从原 design.md 拷贝并按本层范围裁剪。

## Goals / Non-Goals

**Goals:**

- 视频/音频解码、渲染、编码封装的抽象接口定型，全部接口可用 mock 驱动单测。
- 延迟上报作为解码器/渲染器/音频效果接口的一部分强制暴露（同步模块依赖）。
- GPU 异步完成以 fence/完成信号表达在接口层面。
- null/mock 后端与工厂注册，无平台 SDK 可单测。

**Non-Goals:**

- 不实现 VideoToolbox / MediaCodec / Metal / Vulkan|GL / AVAudioEngine / AAudio|Oboe 真机后端。
- 不实现解码、渲染、编码的具体流水线逻辑（属各阶段 change）。
- 不定义色彩空间转换公式、合成混合算法等节点内部实现。

## Decisions

### D17 相关: BufferTraits 与平台后端的载荷铸造

数据面的缓冲基础设施三层构成（2.7 已落地）：

```cpp
BufferTraits { create, destroy, payload_size }  // 后端铸造/销毁真实载荷
BufferHandle { 侵入式原子引用计数 }              // 拷贝 +1；归零归还所属池
FrameRef     { 只读视图 payload()/as<T>() }     // 发布后不可变
```

- 帧的真实载荷（GPU 纹理、CVPixelBuffer、AHardwareBuffer、CPU 字节块）由平台后端经 `BufferTraits` 创建与销毁，核心层只持类型擦除指针；最后一个引用释放时缓冲归还所属帧池，归还可在任意线程发生。
- **一个池只服务一种 (载荷形态, 尺寸, 格式)；复用的单位是池，不是池内缓冲。** 不同宽高的纹理物理上无法互用，禁止混池；图编译时按 (kind, size, format) 建池，池生命周期跟随持久拓扑，不逐帧创建。
- **纹理类载荷必须包装为元数据结构体**（native texture + fence + 宽高/格式）：`payload_size` 置 0，几何信息从结构体读取；fence 与纹理放在同一结构体内，复用时一起归还，避免 GPU 完成信号悬空。
- CVPixelBuffer 等自带引用计数的平台缓冲，由 traits 内部对接系统池（如 `CVPixelBufferPool`），帧池只复用外层 wrapper。

### D14 第 6 条: GPU 异步完成必须以 fence 或完成信号提交

- 解码与渲染接口的异步产物必须携带 fence 或完成信号，不得只依赖命令入队。
- fence 与其保护的纹理在同一结构体内一起流转与归还；消费方在采样前等待 fence。
- mock 渲染器用「立即完成」的 fence 实现，验证接口形态而非真机时序。

### 解码接口定型（对应原 D14 第 1 条的接口面）

- 接口形状：提交压缩包 → 异步取帧；flush 重置状态；能力查询（格式/尺寸上限/会话数）在图编译期调用。
- 解码器实例跨帧复用（图拓扑持久的前提），接口不得要求逐帧重建实例。
- 解码器必须上报延迟：同步模块在呈现时刻对齐计算需要它。
- 禁止解码器在内部丢帧或 latest-wins：token 进、帧出由接口语义保证，丢帧只允许发生在 pump 层。

### 渲染/合成接口与外部纹理互操作

- GPU 上下文由接口持有，渲染节点在渲染 executor 上提交命令；接口层强制执行器亲和（协程恢复绑定节点所属 executor）。
- 外部纹理互操作约束：平台原生纹理（CVPixelBuffer / AHardwareBuffer）经导入接口进入渲染上下文，导入产物与 fence 打包为元数据结构体；导入失败返回错误码。
- 接口按 (kind, size, format) 建纹理池，禁止混池。

### 色彩与 HDR 描述、side data 通道

- 色彩描述（primaries / transfer / matrix / range / bit depth）以值类型随帧传递；接口层只做描述与传递，**不定义转换公式**（转换实现归 video-compose-export 的 `ColorConvertStage`）。
- 渲染配置显式声明输出色彩；能力查询暴露支持的输出格式与传递函数。HDR 能力由后端上报，调用方不得按平台猜测。
- 输出格式枚举覆盖 10bit 与浮点：`rgb10a2`、`rgba16f`、`p210`、`p410`——纯 8bit RGB 枚举不足以表达 HDR 合成。`ColorInfo::bit_depth` 额外可描述 12bit 码流，具体 12bit 输出格式由后端在需要时扩展。
- 每个压缩包携带 **side data 通道**（类型 + 原始字节），承载 HDR 静态元数据与 Dolby Vision RPU 等码流级元数据。这类元数据必须能跨 demux → decode → compose → encode → mux 全链路透传，任意环节静默丢弃视为缺陷。
- side data 的生命周期与包数据相同：由持有包数据的一方保证字节有效；若某环节要把元数据保留到包生命期之外（如 mux 缓存 DV RPU），必须显式拷贝进自有存储。
- 解码输出的 `DecodedFrame` 携带输出表面的色彩描述；渲染输出的 `GpuTexture` 携带同一语义，使色彩信息在每一跳都可判定，而不是靠约定。

### 多图形 API 边界

- 接口不绑定图形 API：Metal / Vulkan / OpenGL 各自以独立后端实现，平台差异只经能力查询暴露。
- 每个渲染器持有独立 GPU 上下文，**不提供跨渲染器共享设备的抽象**。预览与导出并发的设备共享需求出现时另开 change 补共享设备层。
- 纹理句柄只对同一上下文/设备有效，不承诺跨 API 互操作；跨 API 场景按「导入失败 → 降级 CPU 上传」处理。
- fence 是不透明完成标识（`0` = 立即完成），事件/信号量的具体类型归后端；接口不提供通用等待方法，等待在消费方所属后端内完成。

### 音频渲染与延迟契约（对应原 D7 / D9 的接口面）

- 视频节点是协程接口，音频渲染是同步回调接口——两者在接口层就分离：
  - 视频：`Task<FrameRef> execute(const Token&)`
  - 音频：`void render(AudioSpan out, AudioRange r)`
- 音频渲染接口按样本区间拉取；回调路径禁止挂起、加锁、分配内存——接口契约明确声明，mock 设备按区间拉取验证。
- 设备延迟可查询；音频效果阶段的延迟必须上报（`latency()` 为效果接口的一部分），未上报延迟的效果导致音画偏移判定为缺陷。
- 延迟值作为节点能力暴露给同步控制器（播放期音画同步属 playback-sync change）。

**`IAudioOutput`（播放设备输出，拉模型）**

```cpp
struct AudioOutputConfig {
  std::uint32_t sample_rate = 48000;
  std::uint32_t channel_count = 2;
  // 设备边界固定为交错 float32；不做逐后端格式协商
};

class IAudioOutput {
 public:
  virtual ~IAudioOutput() = default;
  virtual core::Status open(const AudioOutputConfig& cfg) = 0;
  // 回调在设备线程上被反复调用，要求把整段 out 填满；禁止挂起/加锁/分配
  virtual core::Status start(void (*fill)(void* user, std::span<float> interleaved_out),
                             void* user) = 0;
  virtual void stop() noexcept = 0;
  virtual std::chrono::nanoseconds device_latency() const noexcept = 0;
  virtual AudioOutputConfig format() const noexcept = 0;
  virtual void close() noexcept = 0;
};
```

- **拉模型**：设备按自身时钟请求样本区间，`fill` 必须在该次调用内填满；欠载由调用方在回调内填静音，设备不做补偿。
- **设备边界是 interleaved float32**：AAudio 原生交错，iOS 可申请交错格式；引擎内部统一 planar float32，边界转换由预渲染线程经 `SampleConverter` 完成，不在回调内做。
- 回调内禁止读锁、禁止堆分配、禁止等待其他执行器；epoch 以原子量读取，变更时填静音并请求上游重置（重置逻辑不在回调内做）。
- mock 设备按区间拉取并可在测试中驱动时钟，用于验证回调无锁/无分配与欠载填静音。

**首版不把音频解码与编码纳入 HAL**

- 首版音频解码与编码只走 FFmpeg，实现位于 `src/mediaflow/ffmpeg/` 子树（沿用「libav 头只出现在该子树」的边界）。HAL 不定义 `IAudioDecoder` / `IAudioEncoder`，避免为一个实现造一套抽象。
- 音频设备输出属于平台差异，仍然必须走 HAL（`IAudioOutput`），由各平台后端实现。
- 后续若引入平台音频硬解/硬编，再以新增接口 + 能力工厂扩展，不修改既有接口。

### 编码与封装接口

- 有序提交：封装接口**按流**只接受严格递增时间戳的提交，同一流乱序返回错误——结构性保证，不做内部重排；不同流之间不要求全局有序。
- 流参数以变体形式提供（视频 / 音频）：视频参数来自编码后端，音频参数来自 AAC 编码阶段（采样率、声道数、AudioSpecificConfig、每帧时长）；封装器不自行选择编码器。
- 交错策略是显式选项（交错 / 非交错），在打开输出时固定；默认交错，非交错用于分片或流式输出。
- 时间戳写入由封装器负责，输出时间戳必须按流递增且时长正确（mock 封装器验证）。
- 编码器能力查询（分辨率/码率/格式）经能力工厂。首版音频编码不进 HAL（只用 FFmpeg AAC），因此本接口只抽象封装，不抽象音频编码器。

### null/mock 后端与工厂注册

- 全部接口提供 null/mock 实现：mock 解码器可产出占位帧、mock 渲染器可产出占位帧、mock 设备可按区间拉取、mock 封装器按流输出递增时间戳。
- 后端经能力工厂注册（runtime-infra 提供）；核心模块测试在无平台 SDK 时选用 mock 后端。
- 遵守 config.yaml 约束：核心代码不含平台 SDK 头文件，平台差异只经能力查询暴露。

## Risks / Trade-offs

- [接口定型过早，真机后端可能倒逼修改] → 先以 mock 驱动核心单测，真机接入期允许接口扩展（加方法向后兼容）；fence 与延迟上报这两项真机强依赖项已前置到接口。
- [外部纹理互操作各平台差异大] → 导入接口返回错误码而非抛异常，平台不支持的路径显式降级为 CPU 上传。
- [mock 与真机行为差异导致测试通过但真机失败] → mock 只验证接口形态与契约（fence、延迟、有序提交），真机验证留待平台后端 change。
