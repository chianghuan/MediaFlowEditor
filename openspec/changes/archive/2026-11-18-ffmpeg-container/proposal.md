## Why

现有变更集（runtime-stream-core、platform-abstraction、video-decode-pipeline、video-compose-export、playback-sync、audio-pipeline、timeline-mapping）覆盖了流核心、平台后端抽象、解码渲染合成同步等全链路模块，但 **容器层（demux/mux）缺失**——设计里反复提到 Demux 节点输出压缩包给 Decoder、导出链 Encoder 输出包给 Mux，但这两个关键节点没有对应的实现层。FFmpeg 是跨平台容器格式处理的业界标准库，无替代方案，必须在编译期动态链接引入，作为 demux/mux 的唯一实现提供者。

引入 FFmpeg 同时解决三个后续模块的前置依赖：

1. **video-decode-pipeline** — Demux 节点从文件读取 H264/H265 压缩包，提交给 IVideoDecoder::submit_packet()
2. **video-compose-export** — Encoder 节点产出编码包，提交给 Mux 写入容器文件（导出终点）
3. **platform-abstraction 3.1** — DecoderConfig.parameter_sets (SPS/PPS) 由 Demux 从文件提取

选择现在引入：流核心和 HAL 接口已基本定型，demux/mux 是视频链首/尾的硬阻塞，后续 pipeline 实现都绕不开文件 IO。

## What Changes

- **BREAKING**：`EncodedPacket` 从纯 `span<const uint8_t>` 值拷贝结构改为 **AVPacket 薄包装**（类型擦除所有者隐藏 FFmpeg 细节，头文件不含任何 libav 头）。HAL 层接口签名不变，但 EncodedPacket 内部持有一份 `av_packet_ref` 语义的所有权，零拷贝 data span + 自动生命周期安全。新增字段：`dts`（B 帧重排必需）、`stream_index`、`bitstream_format`、`parameter_sets_offset`（AnnexB 格式里 SPS/PPS 在 data 内的偏移）。时间基转换（`AVRational → nanoseconds`）留在 ffmpeg/ 层完成，HAL 层只看 nanoseconds。
- 新增 `src/mediaflow/ffmpeg/` 目录，唯一允许 `#include <libavformat|codec|util>.h` 的地方。
- **MultiStreamReader**（原 DemuxStage）：open（文件 + find_stream_info + 提取视频 SPS/PPS 与音频 AudioSpecificConfig）/ seek（按 timeline_ts → stream time_base 整数 av_seek_frame）/ next_packet(kind)（av_read_frame → 按流分流到每流队列 → EncodedPacket 构造）/ flush / close。**音频与视频共享同一个读取器实例**：底层只有一条 IO 顺序流，按流索引分流到视频队列与音频队列，各自独立消费，视频解码耗时不得阻塞音频取包。
- **MuxStage**：open_output（创建 AVFormatContext + 按 StreamParams 变体配置多路 stream/codecpar）/ write_header / submit_packet（接收 EncodedPacket，**按流**校验 pts 严格递增，乱序返回错误码）/ write_trailer / close。**只做封装，不做编码**——编码器后端产出的裸流直接封装。反向 nanoseconds → time_base 转换。写出是否交错由显式选项决定：交错走 `av_interleaved_write_frame`，非交错走 `av_write_frame`（调用方负责给出合法顺序）。
- 新增 `ffmpeg/sample_converter.hpp/.cpp`：基于 swresample 的采样格式 / 声道布局 / 平面↔交错转换原语。它是音频侧唯一允许接触 libswresample 的位置，audio-pipeline 的重采样阶段只调用该原语。
- 新增 `ffmpeg/soft_video_decoder.hpp/.cpp`：**基本软解码后端**（`FFmpegSoftVideoDecoder`，实现 `hal::IVideoDecoder`）。用 libavcodec 解码 H.264/H.265 到平面 YUV 帧，帧缓冲仍走 `FrameBufferPool`，作为无硬件后端环境（Windows 开发机）跑通全链路的解码实现。首版只做软解，不做软编。
- 软解码帧必须能导出**裸 YUV 数据**：解码器暴露实际输出布局（宽、高、像素格式、各平面大小），测试据此把每帧按平面紧凑写出 `.yuv`，用于验证「真正解码出像素」而非只走通包通路。
- `EncodedPacket` 新增 `kind`（video / audio），使包在离开读取器后仍可无歧义路由；`stream_index` 语义保持为容器内的流序号。
- CMake find_package(FFMPEG) + 动态链接 avformat + avcodec + avutil + swresample（严格 LGPL 合规）。各平台预编译包管理由各平台 change 负责，本 change 只声明 find_package 依赖。
- ErrorCode 新增「容器」错误段（500-599）：`container_open_failed`、`container_seek_failed`、`container_read_failed`、`container_write_failed`、`mux_pts_not_monotonic`。
- EncodedPacket 拷贝 = AVPacket ref 计数 +1，析构 = av_packet_unref。零拷贝 data span，payload 不归 EncodedPacket 拥有，底层 AVPacket buffer 持有。

**明确排除的 scope（后续迭代 / 其他 change 承接）：**
- 视频**软编** fallback（FFmpegSoftEncoder）— 后续迭代；本 change 只做软解
- 软解码后端注册到 BackendRegistry 与能力协商 — 归 video-decode-pipeline；本 change 只交付后端实现与可用性
- 音频解码、重采样、效果与混音 — 归 audio-pipeline（其解码后端复用本 change 的 `ffmpeg/` 子树）
- 音频编码（AAC）与导出链装配 — 归 audio-export
- swscale 引入 — 色彩转换留 video-compose-export change（swresample **允许**，仅用于采样格式 / 声道布局 / 平面↔交错转换）
- avfilter / postproc — 不需要
- 字幕流处理 — 暂不支持

## Capabilities

### New Capabilities

- `ffmpeg-container`: FFmpeg 容器处理能力，覆盖多流 demux（共享读取器按流类别分流视频/音频包 → EncodedPacket 产出）、多流 mux（EncodedPacket 写入容器，可选交错）、EncodedPacket 作为 AVPacket 薄包装的跨层数据结构契约、时间基转换、SPS/PPS 与音频 AudioSpecificConfig 提取、swresample 采样格式转换原语（AnnexB / AVCC / 平面-交错格式兼容）。

### Modified Capabilities

（openspec/specs/ 目录暂无已发布 spec，所有行为变更均为引入而非修改）

## Impact

- **依赖**：引入 FFmpeg（动态链接，LGPL 合规），链接 avformat + avcodec + avutil + swresample。各平台的 FFmpeg 包管理（vcpkg / brew / 预编译 XCFramework / NDK .so）由各平台 change 处理；本 change 只声明 find_package(FFMPEG) 依赖。
- **代码**：新增 `src/mediaflow/ffmpeg/` 目录（MultiStreamReader、MuxStage、SampleConverter、EncodedPacket Impl）。`EncodedPacket` 结构变化影响 `IVideoDecoder::submit_packet()` 和 `IVideoEncoder::submit_packet()` 的参数类型（同名字段 + pimpl），但接口签名不变，属于兼容扩展而非 BREAKING（旧 mock 后端可继续构造 EncodedPacket 不带 impl_）。
- **跨层契约**：`EncodedPacket` 是 ffmpeg/ ↔ hal/ ↔ nodes/ 之间的公共协议。读取器分流的视频包直接喂给 Decoder::submit_packet，音频包直接喂给音频解码阶段；编码产物直接喂给 Mux::submit_packet，中间零转换。视频图与音频图**共享同一个读取器实例**，各自只消费自己类别的包。
- **许可证合规**：动态链接 + LGPL 保证闭源分发合规。FFmpeg 头文件只在 ffmpeg/ 目录出现，core/hal/platform 全部不 include libav*。
- **平台无关性**：MultiStreamReader / MuxStage 本身不含平台代码。AVFormatContext / AVPacket 完全跨平台。
