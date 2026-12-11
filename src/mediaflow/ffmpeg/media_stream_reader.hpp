// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#pragma once

// 共享多流读取器：视频图与音频图共用一个实例，按流类别分流压缩包。
//
// 约束（design D4 / D14）：
// 1. 容器文件只有一条顺序 IO 流；两个图不得各自打开文件、各自 seek。
// 2. 按文件顺序（解码顺序）输出包，携带 dts，不做 pts 排序（重排归解码层）。
// 3. 每流独立时间戳展开；不连续必须被上层看见，不得静默归零。
// 4. 预算耗尽时停止读取并返回 not_ready，由上游按背压等待；已入队的包不丢弃。
// 5. 未被订阅的流在打开时标记丢弃，不进入队列（纯视频会话不缓存音频）。
// 6. 本头不包含任何 libav 头；容器原生类型全部藏在 Impl 内。
// 7. 在途阻塞读可被 set_abort(true) 打断并返回 cancelled，不伪装成 EOF 或硬错误。

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include "mediaflow/core/coroutine/task.hpp"
#include "mediaflow/core/error.hpp"
#include "mediaflow/core/runtime/keyframe_index.hpp"
#include "mediaflow/core/trace/trace.hpp"
#include "mediaflow/ffmpeg/encoded_packet.hpp"
#include "mediaflow/hal/media_info.hpp"

namespace mediaflow::ffmpeg {

struct VideoStreamInfo {
  std::uint32_t width = 0;
  std::uint32_t height = 0;
  int rotation_cw = 0;
  bool flip_horizontal = false;
  std::uint32_t sar_num = 1;
  std::uint32_t sar_den = 1;
  std::string codec_name;  // "h264" / "hevc"
  // 容器头声明的色彩描述（未标注字段为 unspecified，由播放/编辑链按标准兜底）。
  hal::ColorInfo color{hal::ColorPrimaries::unspecified, hal::TransferFunction::unspecified,
                       hal::MatrixCoefficients::unspecified, hal::ColorRange::unspecified,
                       hal::BitDepth::unknown};
  // 参数集视图，指向读取器内部存储；顺序见 ParameterSetStore。
  std::vector<std::span<const std::uint8_t>> parameter_sets;
};

struct AudioStreamInfo {
  std::uint32_t sample_rate = 0;
  std::uint32_t channel_count = 0;
  std::string codec_name;  // "aac"
  // AudioSpecificConfig 视图，指向读取器内部存储。
  std::vector<std::span<const std::uint8_t>> parameter_sets;
  std::chrono::nanoseconds frame_duration{0};
};

struct StreamInfo {
  std::uint8_t stream_index = 0;
  StreamKind kind = StreamKind::video;
  VideoStreamInfo video;
  AudioStreamInfo audio;
};

struct ContainerInfo {
  std::chrono::nanoseconds duration{0};
  std::vector<StreamInfo> streams;
  std::optional<std::uint8_t> video_stream_index;
  std::optional<std::uint8_t> audio_stream_index;
};

struct ReaderOptions {
  // 队列字节硬上限：达到上限后不再 av_read_frame，next_packet 返回 not_ready。
  // 上游必须按背压等待，不得把超限当作可忽略的告警（design D4）。
  std::size_t memory_budget = 64U * 1024U * 1024U;
  // 订阅的流类别掩码（1 << StreamKind）。未订阅的流在打开时设为 AVDISCARD_ALL，
  // 不产生包、不占预算；纯视频会话因此不会把整片音频缓存进内存。
  std::uint32_t subscribed_kinds = 0x0FU;
  // 时间戳展开位宽：MPEG-TS 为 33，32 位微秒源为 32，MP4 通常为 64（不回绕）。
  std::uint32_t wrap_bits = 64;
  // 名义帧间隔；未知时留 0，由不连续检测使用 1 秒下限。
  std::chrono::nanoseconds nominal_interval{0};
  // 可选的 token 级追踪；未绑定 Logger 时为空操作。
  core::TokenTracer tracer;
};

struct ReaderStats {
  std::uint64_t packets_read = 0;
  std::uint64_t packets_skipped = 0;
  std::uint64_t budget_overruns = 0;
  std::uint64_t discontinuities = 0;
  std::uint64_t seek_count = 0;
};

// 定位方式。
enum class SeekMode : std::uint8_t {
  // 总是调用容器 seek（默认，保持旧行为）。
  reposition = 0,
  // 目标不早于所有已交付位置且跨度允许时，不跳转、继续前读。
  forward_ok,
};

struct SeekOptions {
  SeekMode mode = SeekMode::reposition;
  // forward_ok 允许的最大前向跨度，以最落后的已交付位置为基准；0 表示不限制。
  // GOP 级精确判定由上层 planner 负责（索引在 core/runtime），读取器只做有界续读。
  std::chrono::nanoseconds max_forward_span{0};
};

// 定位结果：调用方据此决定是否重置下游解码器。
enum class SeekOutcome : std::uint8_t {
  // 已真实跳转：epoch 递增，下游必须 flush。
  repositioned = 0,
  // 未跳转：读取继续前读，队列保留；调用方丢弃 pts < target 的包即可。
  continued,
};

class MediaStreamReader {
 public:
  explicit MediaStreamReader(ReaderOptions options = {});
  ~MediaStreamReader();

  MediaStreamReader(const MediaStreamReader&) = delete;
  MediaStreamReader& operator=(const MediaStreamReader&) = delete;

  // 打开文件并读取流信息；失败返回 container_open_failed。
  core::Expected<ContainerInfo> open(const std::string& path);

  // 定位到不晚于 timeline_ts 的关键帧；失败返回 container_seek_failed。
  // timeline_ts 是素材时间轴时刻（0 = 该素材最早呈现时刻），读取器内部叠加
  // 容器呈现起点（AVFormatContext.start_time）后再定位。
  core::Status seek(std::chrono::nanoseconds timeline_ts);

  // 带策略的定位：forward_ok 时可能以「继续前读」代替容器 seek。
  // 失败返回 container_seek_failed；成功时由结果告知是否发生真实跳转。
  core::Expected<SeekOutcome> seek(std::chrono::nanoseconds timeline_ts, SeekOptions options);

  // 取指定类别的下一个压缩包；无该类流或已读完返回 container_eof。
  core::Task<core::Expected<EncodedPacket>> next_packet(StreamKind kind);

  // 丢弃尚未消费的包并清空容器缓冲；下一个包在原位置继续。
  core::Status flush();

  void close() noexcept;

  const ContainerInfo& info() const noexcept;
  const ReaderStats& stats() const noexcept;
  // 主视频流的关键帧索引（零 IO 直接读取容器内存索引表；无索引的流为空）。
  const core::KeyframeIndex& video_keyframes() const noexcept;

  // seek / flush 会递增；用于上层判断包是否属于旧一代。
  std::uint64_t epoch() const noexcept;

  // 打断在途阻塞读（design D4）：置位后 av_read_frame 返回 AVERROR_EXIT，
  // 读取以 cancelled 收束，供 barrier 在定位前打断阻塞 IO。可跨线程调用。
  void set_abort(bool abort) noexcept;
  bool aborting() const noexcept;
  // 最近一次读是否因 AVERROR_EXIT 被中途打断（若为 true 则下一次定位必须硬 seek 重同步）。
  bool io_interrupted() const noexcept;

 private:
  class Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace mediaflow::ffmpeg
