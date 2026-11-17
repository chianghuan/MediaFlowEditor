## Context

动机见 [proposal.md](./proposal.md)。这里只记录影响实现方式的现状与约束。

**现状**

- HAL 解码接口已落地，`EncodedPacket` 已提取为公共头 `src/mediaflow/hal/encoded_packet.hpp`（含 `stream_index`/`kind` 与 `side_data` 通道）。
- `core` 已有协程 `Task`、`sync_wait`、`SerialExecutor`、`ErrorCode`/`Expected`/`Status`、trace 上报。
- 构建为 CMake 3.25 + C++20，`mediaflow` 下按 `core` / `hal` / `platform` 三层组织，`hal` 拆为 INTERFACE（接口头）与 STATIC（mock 后端）。
- 尚无任何容器层代码，也没有引入第三方库的先例（FFmpeg 是第一个）。

**约束**

- 核心与接口层不得包含平台 SDK 头文件；FFmpeg 虽非平台 SDK，但同样只允许出现在单一子树内，避免依赖扩散到 core/hal 头文件。
- 异步 IO 优先用协程表达（项目约束），容器读写接口与解码接口保持一致的协程形态。
- 许可证严格合规：动态链接，LGPL，不启用 GPL 组件。
- 主链路确定性契约（runtime-stream-core D14）要求容器层不得做隐式重排或丢包。

## Goals / Non-Goals

**Goals:**

- 定义容器层的数据面契约：`EncodedPacket` 成为 demux / decoder / encoder / mux 之间唯一流转的压缩数据单位，零 payload 拷贝，生命周期由 FFmpeg 引用计数承接。
- 读取器以单实例多流形态存在，按流类别分流，供视频图与音频图共享；Mux 支持视频 + 音频多流与可选交错。
- Demux 与 Mux 以有状态、可复用的对象形态存在，支持 seek/flush，供持久拓扑跨帧复用。
- 把「容器时间基」隔离在容器层内，对外只暴露 `std::chrono::nanoseconds`。
- 构建上做到：未安装 FFmpeg 时项目仍可配置与构建其余模块，容器层目标显式跳过。

**Non-Goals:**

- 不实现视频软解/软编后端（后续迭代）。
- 不实现音频解码、重采样阶段、效果、混音（归 audio-pipeline）与音频编码（归 audio-export）；只提供容器读取/写入与采样格式转换原语。
- 不做 pts 重排（重排归解码层），不做帧级 seek 精度补偿（归 video-decode-pipeline 的 clip 起点处理）。
- 不定义 Source/Sink 节点本身，只提供节点可直接调用的容器原语。
- 不抽象 demux/mux 接口（FFmpeg 为唯一实现，见 proposal）。

## Decisions

### D1: 目录与依赖边界

```
src/mediaflow/ffmpeg/
├── CMakeLists.txt
├── encoded_packet.hpp      数据面类型（不含任何 libav 头）
├── encoded_packet.cpp      FFmpeg 所有者/deleter + 拷贝语义
├── time_base.hpp/.cpp      ns <-> AVRational 换算
├── parameter_sets.hpp/.cpp extradata / AnnexB-NAL / AudioSpecificConfig 提取
├── multi_stream_reader.hpp/.cpp  共享多流读取与分流
├── mux_stage.hpp/.cpp      多流封装（可选交错）
├── sample_converter.hpp/.cpp     swresample 采样格式/布局转换
└── (tests 在 tests/unit 下)
```

- 只有本子树内允许 `#include <libavformat/...>`、`<libavcodec/...>`、`<libavutil/...>`、`<libswresample/...>`。
- `core` / `hal` / `platform` 不出现任何 libav 头，也不链接 libav 库。
- `encoded_packet.hpp` 只依赖标准库与 `core/error.hpp`，因此 `hal` 可以包含它而不引入 FFmpeg 依赖。
- 音频解码与编码后端同样位于本子树（供 audio-pipeline / audio-export 调用），保证 libav 头不外泄。

备选：把容器层放进 `hal/`。否决——HAL 语义是硬件/平台后端抽象，容器是软件格式处理，混层会让「HAL 不含第三方库」这条边界失效。

### D2: EncodedPacket 采用「数据面薄壳 + 类型擦除所有者」

```cpp
enum class StreamKind : std::uint8_t { video, audio, subtitle, data };

struct EncodedPacket {
  std::span<const std::uint8_t> data;      // 容器原生字节，零拷贝
  std::chrono::nanoseconds pts{0};         // 已换算为绝对时间
  std::chrono::nanoseconds dts{0};         // 解码顺序时间；无 B 帧时等于 pts
  std::uint8_t stream_index = 0;
  StreamKind kind = StreamKind::video;     // 分流后的类别，离开读取器后仍可无歧义路由
  bool is_key_frame = false;
  bool contains_parameter_sets = false;    // 包内自带 SPS/PPS/VPS
  std::uint32_t parameter_sets_offset = 0; // 参数集在 data 内的起始偏移
  BitstreamFormat bitstream_format = BitstreamFormat::avcc;

  // HDR 静态元数据 / Dolby Vision RPU 等码流级附属数据，必须全链路透传。
  std::span<const SideDataEntry> side_data;

  // 类型擦除所有者：仅由 demux 填充；普通构造为空表示「不拥有数据」。
  std::shared_ptr<const void> owner;
};
```

理由：

1. **零拷贝**：`data` 直接指向 `AVPacket` 的 buffer；`owner` 持有一份 `av_packet_ref` 语义的所有权，拷贝 `EncodedPacket` 只增加 `shared_ptr` 引用计数，不做 `av_packet_ref` 的逐包结构拷贝。
2. **分层不破**：头文件里没有任何 libav 类型，`hal`/mock 单测可以在未安装 FFmpeg 的环境下构造 `EncodedPacket{data, pts}`（`owner` 为空）而不产生链接依赖。
3. **生命周期确定**：`owner` 的 deleter 在 `ffmpeg/encoded_packet.cpp` 内定义（内部 `av_packet_unref` 并释放 `AVPacket`），最后一个引用释放时归还 FFmpeg buffer；与 `FrameRef` 的引用计数语义同构。
4. **side data 不丢失**：demux 从 `AVPacket::side_data` 构造 `SideDataEntry` 视图（HDR 静态元数据、Dolby Vision RPU 等），同样由 `owner` 的引用计数保护；任何把元数据保留到包生命期之外的环节（如 mux 缓存 RPU）必须自行拷贝。

备选 A：`std::unique_ptr<Impl>` pimpl。否决——`Impl` 析构必须在某个 TU 内可见，导致任何构造/析构 `EncodedPacket` 的目标都必须链接 libav，mock 单测被迫依赖 FFmpeg。

备选 B：直接持有 `AVPacket` 成员（类型出现在头文件）。否决——`hal` 头会暴露 libavcodec，违背 D1。

备选 C：保持纯 span 值结构、由 demux 侧保证 AVPacket 存活。否决——跨节点/跨协程传递时无法表达所有权，容易悬空。

代价：demux 每包多一次 `shared_ptr` 控制块分配；与 `av_read_frame` 的解析成本相比可忽略。若后续 profiling 显示热点，可替换为自定义侵入式指针，`EncodedPacket` 的公开语义不变。

### D3: 时间基只在容器层内存在

- demux 出口：`pts_ns = av_rescale_q(pkt.pts, stream->time_base, {1, 1'000'000'000})`；`AV_NOPTS_VALUE` 映射为 `dts = pts` 的兜底并在 trace 中记录一次。
- mux 入口：反向 `av_rescale_q(pts_ns, {1, 1'000'000'000}, stream->time_base)` 写入 `AVPacket`。
- 理由：`Token.timeline_ts`、`DecodedFrame.pts`、时间映射全部使用 `nanoseconds`，容器时间基一旦外泄，每个后端都要重复换算且拿不到 `AVStream` 上下文。

备选：全链路保留 `(value, time_base)` 二元组。否决——会把 `AVRational` 语义泄漏到 core，且 ns 到容器时间基的舍入策略应该集中在一处（容器层）。

### D3b: 时间戳展开与不连续

容器层必须把协议/容器的原始时间戳转换为「0 起、单调、已展开」的 int64 纳秒，再交给上层。理由：

- MPEG-TS 的 PTS 是 33 位 @90kHz，约 26.5 小时回绕到 0；部分移动端/RTSP 源使用 32 位微秒，约 71.6 分钟回绕；编码器重连会直接把 PTS 重置为 0。
- `FrameIndex` 按 `pts` 严格升序建索引，对回退帧直接忽略；未展开的回绕会让后续帧全部被丢弃，表现为画面冻结或索引永远不完整。
- `warp()` 与 clip 的 `source_in/source_out` 假定源时间从 0 起；绝对纪元时间（如 Unix 微秒）直接换算会挤占 int64 纳秒余量。

每流维护独立展开器：

1. 原点：首个 DTS（缺失时用 PTS）作为 0 点，负起点自然平移。
2. 回绕跟踪使用 DTS 而非 PTS：PTS 因 B 帧可回退，DTS 才反映解码顺序。
3. 模增量：`delta = (raw - last_raw) mod 2^bits`；`delta < 2^(bits-1)` 视为前进（含跨回绕）。
4. 阈值：回退，或前跳超过 `max(1s, 2×名义帧间隔)`，判定为不连续。
5. 不连续：`unwrapped = last_unwrapped + 名义间隔` 重基，并向上层报告一次事件；导出态由上层决定失败或切段，禁止静默映射为 0。
6. 位宽由 demuxer/协议提供（MPEG-TS 为 33、32 位微秒源为 32、MP4 通常为 64），不是全局常量；64 位流一般只做原点归一化。
7. 展开后的 DTS 必须严格递增；换算到纳秒前检查不越 int64（约 292 年）。

不连续事件放在 `EncodedPacket` 的字段或读取器的一次性事件中均可，但必须在同一次读取中可被上层看到，不得依赖时序或轮询。

### D4: MultiStreamReader——单实例多流读取，按流类别分流

音频图与视频图**共享同一个读取器实例**：容器文件只有一条顺序 IO 流，两图各自独立开一个 demux 会产生两份文件句柄、两套 seek 位置与两次 find_stream_info，且无法保证 seek 后两图读到同一位置的包。因此读取器按流类别分流，而不是按图各建一个 demux。

```cpp
namespace mediaflow::ffmpeg {

struct VideoStreamInfo {
  std::uint32_t width = 0;
  std::uint32_t height = 0;
  std::string codec_name;                     // "h264" / "hevc"
  std::vector<std::span<const std::uint8_t>> parameter_sets;  // SPS,PPS / VPS,SPS,PPS
};

struct AudioStreamInfo {
  std::uint32_t sample_rate = 0;
  std::uint32_t channel_count = 0;
  std::string codec_name;                     // "aac"
  std::vector<std::span<const std::uint8_t>> parameter_sets;  // AudioSpecificConfig
  std::chrono::nanoseconds frame_duration{0}; // 每帧样本数换算的时间，供离线输出计算
};

struct StreamInfo {
  std::uint8_t stream_index = 0;
  StreamKind kind = StreamKind::video;
  VideoStreamInfo video;   // kind == video 时有效
  AudioStreamInfo audio;   // kind == audio 时有效
};

struct ContainerInfo {
  std::chrono::nanoseconds duration{0};
  std::vector<StreamInfo> streams;
  std::optional<std::uint8_t> video_stream_index;   // 首个视频流
  std::optional<std::uint8_t> audio_stream_index;   // 首个音频流
};

class MultiStreamReader {
 public:
  core::Expected<ContainerInfo> open(const std::string& path);
  core::Status seek(std::chrono::nanoseconds timeline_ts);   // 全流统一 seek，每 epoch 一次
  core::Task<core::Expected<core::EncodedPacket>> next_packet(StreamKind kind);
  core::Status flush();   // 清空 avformat 缓冲、所有流队列并递增流 epoch
  void close() noexcept;
  const ContainerInfo& info() const noexcept;
};

}  // namespace mediaflow::ffmpeg
```

**分流与线程模型**

- 读取器在单一 IO serial executor 上独占运行，是唯一触碰 `AVFormatContext` 的执行者；`av_read_frame` 读到的包按 `stream_index → StreamKind` 投递到每流独立的有界队列，`next_packet(kind)` 只从对应队列取包。
- **视频解码不得阻塞音频取包**：队列满时不是阻塞整条读取，而是让该流包进入该流的溢出区（仍受总内存预算约束）；只有总预算耗尽才暂停读取。任何情况下都不丢弃包（D14 确定性契约），预算触发的是暂停，不是丢帧。音频包优先入队。
- 每个流队列带一个 epoch 计数；`seek/flush` 由 transport 在同一 epoch 边界调用**一次**，读取器清空全部队列并递增 epoch。正在等待的消费者以「已 flush」结果返回并各自重置解码/效果状态，避免两图一边已到新位置、一边仍在旧位置。
- 读取器仍非线程安全：并发安全由「单 IO executor + 每流队列的消费者各自单线程」保证，不引入内部锁。图节点层的 `DemuxStage`（video-decode-pipeline）与 `AudioDemuxStage`（audio-pipeline）都只是该读取器的消费者，不各自持有 `AVFormatContext`。

**读取语义**

- 按文件顺序（解码顺序）输出包，携带 `dts`；**不做 pts 排序**。设计上「预读重排」归解码阶段，读取器若再排一次会造成双重重排与额外延迟。
- 某类别无对应流时，`next_packet(kind)` 立即返回 `container_eof`；未请求类别的包被跳过并计入 trace。
- `seek` 使用 `av_seek_frame(..., AVSEEK_FLAG_BACKWARD)` 定位到不晚于目标的关键帧；精确到帧由上层丢弃 `pts < target` 的包完成（Non-Goal 已声明）。
- `flush` 清空 `avformat` 内部缓冲并重置 EOF 标志；不重新打开文件。
- 协程形态：本地文件读取是短时阻塞，实现上在 IO 执行器上直接返回就绪结果（与 mock 解码器的「立即完成」协同一形态），`sync_wait` 可驱动，便于单测；不自行创建线程。**不套 actor**——runtime-stream-core D16 限定了 actor 适用面（Transport/GraphController、DecodeSession、AudioEngine），容器 stage 不在其中。

备选 A：两图各建一个 DemuxStage。否决——双句柄、双 seek 位置、双 find_stream_info，seek 后两图可能读到不同位置的包，且音频与视频的 epoch 难以原子对齐。

备选 B：一次性函数式 API（`open → 读全部 → close`）。否决——持久拓扑要求读取器与解码器一样跨帧复用，seek 后不重建。

### D5: MuxStage 只封装不编码，多流按流校验顺序，交错可选

```cpp
struct AudioStreamParams {
  AudioCodec codec = AudioCodec::aac;             // 首版仅 AAC-LC
  std::uint32_t sample_rate = 0;
  std::uint32_t channel_count = 0;
  std::span<const std::uint8_t> extradata;        // AudioSpecificConfig
  std::chrono::nanoseconds frame_duration{0};     // 每帧时长，写入 time_base
};

struct StreamParams {
  StreamKind kind = StreamKind::video;
  VideoStreamParams video;   // kind == video 时有效
  AudioStreamParams audio;   // kind == audio 时有效
};

struct MuxOptions {
  bool interleave = true;    // true: av_interleaved_write_frame；false: av_write_frame
};

class MuxStage {
 public:
  core::Status open_output(const std::string& path,
                           const std::string& container_format,   // "mp4" / "mov" / "mkv"
                           std::span<const StreamParams> streams,
                           const MuxOptions& options = {});
  core::Status write_header();
  core::Status submit_packet(const core::EncodedPacket& packet);
  core::Status write_trailer();
  void close() noexcept;
};
```

- `StreamParams` 由编码阶段产出（视频硬编后端 / audio-export 的 AAC 编码阶段），MuxStage 直接填各 `AVStream::codecpar`，**不调用 `avcodec_open2`**。无音频参数时只建视频流，行为与仅视频导出一致。
- `submit_packet` **按流**维护 `last_pts_[stream_index]`，要求同一流的 `pts > last_pts_`，否则返回 `ErrorCode::mux_pts_not_monotonic`；跨流之间不要求全局有序（音频 0ms 后跟视频 0ms 是合法的）。乱序是结构性拒绝，不做内部重排缓冲。
- **交错是显式选项**：`interleave=true`（默认，适合 MP4/MOV 可寻址输出）经 `av_interleaved_write_frame` 由 muxer 按 dts 缓冲交错，调用方只需保证每流有序；`interleave=false` 经 `av_write_frame` 按调用方给出的顺序原样写出（适合分片/流式输出或离线「先全部视频再全部音频」的批量写出），此时顺序合法性由调用方负责，容器层仍做每流递增校验。选项在 `open_output` 固定，一个文件内不切换。
- 比特流格式不统一：容器原生格式（MP4/MOV → AVCC；TS/MKV → AnnexB）由 `EncodedPacket.bitstream_format` 表达。mux 侧在写出前按目标容器要求决定是否经 `av_bsf`（`h264_mp4toannexb` / `hevc_mp4toannexb`）转换，转换器在 `open_output` 时建好、生命周期跟随 MuxStage。音频包不做 bsf 转换。
- `write_header` 前必须完成全部 stream 配置；`write_trailer` 后立即 flush 到文件。

备选 A：不提供交错选项，永远用 `av_interleaved_write_frame`。否决——分片/流式容器与非交错批量写出无法表达，且 interleaved 模式下 muxer 的 dts 缓冲会掩盖调用方的顺序错误。

备选 B：强制全链路统一为 AVCC。否决——TS/MKV 需要 AnnexB，统一后必然在某一端隐式反向转换，错误更难定位。

### D6: 构建与依赖

```cmake
# src/mediaflow/ffmpeg/CMakeLists.txt（要点）
find_package(FFMPEG QUIET)               # 优先 CONFIG 模式，回退 pkg-config
if(FFMPEG_FOUND)
  add_library(mediaflow_ffmpeg STATIC ...)
  target_link_libraries(mediaflow_ffmpeg
    PUBLIC  mediaflow_core
    PRIVATE avformat avcodec avutil swresample)     # 动态库，LGPL 合规
  target_compile_definitions(mediaflow_ffmpeg PUBLIC MEDIAFLOW_HAS_FFMPEG=1)
  add_library(mediaflow::ffmpeg ALIAS mediaflow_ffmpeg)
else()
  message(WARNING "FFmpeg 未找到：跳过 mediaflow_ffmpeg，demux/mux 不可用")
endif()
```

- 动态链接是许可证要求，不是偏好：静态链接 LGPL 库会触发目标文件重链接义务。
- **允许 `swresample`（LGPL），禁止 `swscale`**：音频在容器/解码侧是平面 float32，设备边界是交错 float32，采样格式与声道布局转换不可避免。为避免每个音频阶段各自接触 libswresample，转换收敛到本子树的 `SampleConverter`（`sample_converter.hpp/.cpp`）；`audio-pipeline` 只调用该原语，头文件里不出现 libav。`swscale` 仍然禁止——色彩转换归 video-compose-export 的自研 `ColorConvertStage`。
- 不启用 GPL 组件（`--enable-gpl` 关闭）；因此**不能链接 libx264**——软编 fallback 若需 H.264 编码器，后续迭代必须选 openh264（BSD）或走平台硬编。音频编码用 FFmpeg 原生 `aac` 编码器（LGPL），见 audio-export。
- 无 FFmpeg 时不编造 stub 实现：容器目标整体跳过，依赖它的测试不注册。假实现返回错误码会掩盖「环境缺依赖」这一事实，且新增需长期维护的死代码。
- 单测：`tests/unit` 中新增容器测试，链接 `mediaflow::ffmpeg`；这些测试在 `FFMPEG_FOUND` 为假时不加入目标列表。

### D6b: SampleConverter——平面/交错与采样格式边界

```cpp
enum class SampleFormat : std::uint8_t { f32_planar, f32_interleaved, s16_interleaved };

class SampleConverter {                 // 内部持 SwrContext，生命周期跟随调用方
 public:
  core::Status configure(SampleFormat in_format, std::uint32_t in_rate,
                         std::uint32_t in_channels, SampleFormat out_format,
                         std::uint32_t out_rate, std::uint32_t out_channels);
  core::Expected<std::size_t> convert(std::span<const float> in, std::size_t in_frames,
                                      std::span<float> out, std::size_t out_capacity);
  std::size_t max_output_frames(std::size_t in_frames) const noexcept;
  core::Status reset() noexcept;        // seek/flush 时清空重采样内部状态
};
```

- 图内部契约是 **planar float32**；设备边界与离线输出边界是 **interleaved float32**。转换只发生在边界与显式的重采样阶段，不在每个节点内部做。
- `convert` 由调用方提供输出缓冲（实时回调路径禁止分配），`max_output_frames` 供调用方预分配；回调内不复用会重新分配的接口。
- `reset` 是 seek/flush 的唯一状态清空入口，避免重采样器携带跨 seek 的插值历史导致爆音。
- 该原语同时承担采样率转换（供 playback-sync 的比率微调）与声道布局转换；比率微调通过 `configure` 重设 out_rate 表达，不做隐式的每块比率参数。

### D7: 参数集提取（供 DecoderConfig / 音频解码配置）

**视频参数集**优先级：

1. `stream->codecpar->extradata`（AVCC/HVCC 记录）→ 解析为 `[SPS, PPS]` 或 `[VPS, SPS, PPS]` 分段，`open()` 时完成，`StreamInfo::video.parameter_sets` 指向读取器内部持有的拷贝。
2. extradata 为空时，扫描首个关键帧的 in-band NAL（AnnexB 起始码），提取并同样缓存，同时在该包的 `contains_parameter_sets` / `parameter_sets_offset` 上标注。

上层把 `StreamInfo::video.parameter_sets` 直接赋给 `DecoderConfig.parameter_sets`；`configure` 是同步调用且后端会立即拷贝，因此读取器的生命周期只需覆盖到 configure 返回。

**音频参数集**：AAC 的 `codecpar->extradata` 即 AudioSpecificConfig（ASC），原样交付给音频解码后端，不解析、不改写；`AudioStreamInfo.parameter_sets` 中只有一项。音频解码后端在 `open` 时用它初始化 `AVCodecContext`，上层同样不接触容器时间基。

### D8: 错误码与可观测性

新增「容器」错误段（与解码 100-199、渲染 200-299、音频 300-399、同步 400-499 并列）：

```cpp
// 容器：500-599
container_open_failed  = 500,
container_seek_failed  = 501,
container_read_failed  = 502,
container_write_failed = 503,
mux_pts_not_monotonic  = 504,
```

- 每次 `av_*` 返回负值时，用 `av_strerror` 取文本写入当前 token 的 trace，再映射为上述错误码；错误码本身不携带动态消息（沿用 core/error 的零分配约定）。
- 读到 EOF 是正常结束，用 `Expected` 的独立错误码区分（`container_read_failed` 不用于 EOF；EOF 由 `next_packet()` 返回 `ErrorCode::none` 之外的专用值，见 tasks 阶段最后确认，倾向直接返回 `container_eof`）。

### D9: 与 platform-abstraction 的衔接顺序

`EncodedPacket` 定义位置从 `hal/encoded_packet.hpp` 迁到 `ffmpeg/encoded_packet.hpp`，HAL 侧改为包含新头（`hal/encoded_packet.hpp` 保留为转发头或直接删除，二选一在落地时定）。字段只增不减，mock 解码器与现有测试的构造辅助需要补充 `dts` 的默认值（已有默认值，改动最小）。

落地顺序：先 `encoded_packet` 新定义 + 迁移 include（保持全量测试绿）→ 再 MultiStreamReader → 再 MuxStage → 再 SampleConverter → 最后参数集与 bsf 收口。

## Risks / Trade-offs

- [FFmpeg 未安装时 CI 无法验证容器层] → CMake 显式 WARNING 并在配置期跳过该目标；CI 镜像需预装 FFmpeg，此项写入 tasks 的环境前置。
- [`shared_ptr` 所有者带来的每包额外分配] → 与 `av_read_frame` 解析成本相比可忽略；若成为热点可换侵入式指针，公开语义不变。
- [容器原生比特流格式不一致导致 mux 写出坏文件] → `bitstream_format` 显式标注 + mux 侧 bsf 转换；首个迭代矩阵限定 MP4/MOV + H.264/H.265，MKV/TS 走扩展矩阵。
- [seek 落在关键帧前导致上层拿到过早的包] → 明确由源节点按 `pts < target` 丢弃；读取器不做帧级精确 seek（Non-Goal）。
- [LGPL 合规被误用成静态链接] → 构建脚本只允许动态链接 `av*` / `swresample`；软编 fallback 禁止引入 libx264（GPL）。
- [MultiStreamReader 的共享读取被误用成跨线程直调] → 文档与头注释声明单 IO executor 归属；消费者只经每流队列取包。
- [视频消费过慢导致音频取包被拖住] → 每流独立队列 + 总预算暂停策略，音频包优先入队；预算触发暂停而非丢包。
- [平面/交错与采样率转换散落在各音频阶段] → 统一收敛到 `SampleConverter`，其他模块不得包含 libswresample 头。
- [FFmpeg 大版本 API 差异（如 `av_bsf` 相关头位置变化）] → 记录最低支持版本，构建期做版本检测（`libavformat >= 59`，对应 FFmpeg 5.0+）。

## Migration Plan

1. 新增 `src/mediaflow/ffmpeg/`，先只落 `encoded_packet.hpp/.cpp` 与 `time_base`。
2. 把 `video_decoder.hpp` 的 `EncodedPacket` 定义替换为 `#include "mediaflow/ffmpeg/encoded_packet.hpp"`，跑全量单测确认 75 项保持通过（mock 解码器不链接 FFmpeg）。
3. 落 MultiStreamReader + 单测（合成样本由 `ffmpeg` CLI 生成，或使用仓内小样本；需含音频流与 B 帧）。
4. 落 MuxStage + 单测（写出的文件用 FFmpeg 读回校验每流时间戳递增、交错/非交错两种模式与时长）。
5. 落 SampleConverter + 单测（平面↔交错、采样率、声道布局往返误差）。
6. 参数集提取与 bsf 转换收口，补充 `StreamInfo::video.parameter_sets → DecoderConfig` 与 `AudioStreamInfo.parameter_sets → 音频解码配置` 的集成测试。

回滚：删除 `ffmpeg/` 子目录与 CMake target，把 `EncodedPacket` 定义搬回 `hal/encoded_packet.hpp`；其余层无改动。

## Open Questions

- MKV / TS 容器与 H.264 AnnexB 是否进入首个交付矩阵，还是仅 MP4/MOV + AVCC（倾向后者，前者列入扩展矩阵）。
- 软编 fallback 的编码器选型（openh264 或平台硬编）留待后续迭代定标。
- 是否需要 `container_eof` 独立错误码，还是在 tasks 阶段用 `Expected` 之外的可选返回表达（倾向独立错误码，语义最直接）。
