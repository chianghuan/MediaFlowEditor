// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#include "mediaflow/ffmpeg/soft_video_decoder.hpp"
#include "mediaflow/ffmpeg/color_mapping.hpp"

#include <algorithm>
#include <cstring>
#include <deque>
#include <limits>
#include <string>
#include <string_view>
#include <thread>
#include <utility>

#include "mediaflow/core/runtime/buffer_pool.hpp"

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/error.h>
#include <libavutil/frame.h>
#include <libavutil/imgutils.h>
#include <libavutil/pixfmt.h>
}

namespace mediaflow::ffmpeg {
namespace {

constexpr AVRational kNanosecondsTimeBase{1, 1'000'000'000};
constexpr std::uint32_t kMaxDimension = 8192;

std::string error_text(int error) {
  char buffer[AV_ERROR_MAX_STRING_SIZE] = {};
  av_strerror(error, buffer, sizeof(buffer));
  return std::string(buffer);
}

bool map_av_format(int format, YuvFormat& out) noexcept {
  switch (format) {
    case AV_PIX_FMT_YUV420P:
      out = YuvFormat::yuv420p;
      return true;
    case AV_PIX_FMT_YUV420P10LE:
      out = YuvFormat::yuv420p10le;
      return true;
    case AV_PIX_FMT_YUV422P:
      out = YuvFormat::yuv422p;
      return true;
    case AV_PIX_FMT_YUV444P:
      out = YuvFormat::yuv444p;
      return true;
    case AV_PIX_FMT_NV12:
      out = YuvFormat::nv12;
      return true;
    default:
      return false;
  }
}

AVPixelFormat av_format_of(YuvFormat format) noexcept {
  switch (format) {
    case YuvFormat::yuv420p:
      return AV_PIX_FMT_YUV420P;
    case YuvFormat::yuv420p10le:
      return AV_PIX_FMT_YUV420P10LE;
    case YuvFormat::yuv422p:
      return AV_PIX_FMT_YUV422P;
    case YuvFormat::yuv444p:
      return AV_PIX_FMT_YUV444P;
    case YuvFormat::nv12:
      return AV_PIX_FMT_NV12;
  }
  return AV_PIX_FMT_NONE;
}

// get_format 回调：在解码器给出的候选里挑第一个平面 YUV 格式；都不支持时返回 NONE。
AVPixelFormat select_planar_yuv(AVCodecContext* /*context*/, const AVPixelFormat* formats) {
  for (const AVPixelFormat* candidate = formats; *candidate != AV_PIX_FMT_NONE; ++candidate) {
    YuvFormat ignored = YuvFormat::yuv420p;
    if (map_av_format(*candidate, ignored)) {
      return *candidate;
    }
  }
  return AV_PIX_FMT_NONE;
}

AVCodecID codec_id_from_name(std::string_view name) noexcept {
  if (name == "h264" || name == "avc" || name == "avc1") {
    return AV_CODEC_ID_H264;
  }
  if (name == "hevc" || name == "h265" || name == "hvc1" || name == "hev1") {
    return AV_CODEC_ID_HEVC;
  }
  return AV_CODEC_ID_NONE;
}

// 把参数集按 AnnexB 起始码拼成 extradata；调用方在 configure 返回后可释放原始字节。
bool attach_extradata(AVCodecContext& context,
                      const std::vector<std::span<const std::uint8_t>>& sets) {
  std::size_t total = 0;
  for (const auto& set : sets) {
    total += 4 + set.size();
  }
  if (total == 0) {
    return true;
  }
  auto* buffer = static_cast<std::uint8_t*>(av_mallocz(total + AV_INPUT_BUFFER_PADDING_SIZE));
  if (buffer == nullptr) {
    return false;
  }
  std::size_t offset = 0;
  for (const auto& set : sets) {
    buffer[offset++] = 0;
    buffer[offset++] = 0;
    buffer[offset++] = 0;
    buffer[offset++] = 1;
    if (!set.empty()) {
      std::memcpy(buffer + offset, set.data(), set.size());
      offset += set.size();
    }
  }
  av_freep(&context.extradata);
  context.extradata = buffer;
  context.extradata_size = static_cast<int>(total);
  return true;
}

// 长度前缀（AVCC/HVCC）→ 起始码，直接写入目标缓冲（4 字节长度前缀与 4 字节起始码等长，
// 总长度与 input.size() 完全一致）。字节布局非法时不产生部分结果。
bool avcc_to_annexb_into(std::span<const std::uint8_t> input, std::uint8_t* out) noexcept {
  // 先校验完整 NALU 链，非法包直接失败。
  std::size_t position = 0;
  while (position < input.size()) {
    if (input.size() - position < 4) {
      return false;
    }
    const std::size_t length = (static_cast<std::size_t>(input[position]) << 24) |
                               (static_cast<std::size_t>(input[position + 1]) << 16) |
                               (static_cast<std::size_t>(input[position + 2]) << 8) |
                               static_cast<std::size_t>(input[position + 3]);
    position += 4;
    if (length == 0 || length > input.size() - position) {
      return false;
    }
    position += length;
  }

  position = 0;
  while (position < input.size()) {
    const std::size_t length = (static_cast<std::size_t>(input[position]) << 24) |
                               (static_cast<std::size_t>(input[position + 1]) << 16) |
                               (static_cast<std::size_t>(input[position + 2]) << 8) |
                               static_cast<std::size_t>(input[position + 3]);
    out[position] = 0;
    out[position + 1] = 0;
    out[position + 2] = 0;
    out[position + 3] = 1;
    position += 4;
    std::memcpy(out + position, input.data() + position, length);
    position += length;
  }
  return true;
}

struct AvPacketDeleter {
  void operator()(AVPacket* pkt) const noexcept {
    if (pkt != nullptr) {
      av_packet_free(&pkt);
    }
  }
};
using AvPacketPtr = std::unique_ptr<AVPacket, AvPacketDeleter>;

// 拷贝 YUV 平面并去掉 AVFrame::linesize 行对齐填充；无填充时按整平面一次 memcpy。
void copy_planes(const AVFrame& frame, const YuvLayout& layout, const int (&linesizes)[4],
                 std::uint8_t* destination) noexcept {
  std::size_t offset = 0;
  for (std::size_t plane = 0; plane < layout.plane_sizes.size(); ++plane) {
    const int row_bytes = linesizes[plane];
    if (row_bytes <= 0 || frame.data[plane] == nullptr) {
      return;
    }
    if (frame.linesize[plane] == row_bytes) {
      std::memcpy(destination + offset, frame.data[plane], layout.plane_sizes[plane]);
    } else {
      const std::size_t rows =
          layout.plane_sizes[plane] / static_cast<std::size_t>(row_bytes);
      for (std::size_t row = 0; row < rows; ++row) {
        std::memcpy(destination + offset + row * static_cast<std::size_t>(row_bytes),
                    frame.data[plane] + static_cast<std::ptrdiff_t>(row) * frame.linesize[plane],
                    static_cast<std::size_t>(row_bytes));
      }
    }
    offset += layout.plane_sizes[plane];
  }
}

}  // namespace

YuvLayout make_yuv_layout(YuvFormat format, std::uint32_t width, std::uint32_t height) {
  YuvLayout layout;
  layout.width = width;
  layout.height = height;
  layout.format = format;
  layout.bytes_per_sample = format == YuvFormat::yuv420p10le ? 2 : 1;
  if (width == 0 || height == 0) {
    return layout;
  }

  const AVPixelFormat av_format = av_format_of(format);
  if (av_format == AV_PIX_FMT_NONE) {
    return layout;
  }
  int linesizes[4] = {};
  if (av_image_fill_linesizes(linesizes, av_format, static_cast<int>(width)) < 0) {
    return layout;
  }
  // 用紧凑行宽算平面大小，即去掉行对齐填充后的排布。
  const std::ptrdiff_t strides[4] = {linesizes[0], linesizes[1], linesizes[2], linesizes[3]};
  std::size_t sizes[4] = {};
  if (av_image_fill_plane_sizes(sizes, av_format, static_cast<int>(height), strides) < 0) {
    return layout;
  }
  for (int plane = 0; plane < 4; ++plane) {
    if (sizes[plane] == 0) {
      break;
    }
    layout.plane_sizes.push_back(sizes[plane]);
  }
  return layout;
}

class FFmpegSoftVideoDecoder::Impl {
 public:
  explicit Impl(SoftDecoderOptions options) : options_(std::move(options)) {}
  ~Impl() { reset_session(); }

  hal::DecoderCapabilities capabilities() const noexcept {
    return hal::DecoderCapabilities{
        .codec = "h264",
        .max_width = kMaxDimension,
        .max_height = kMaxDimension,
        .max_session_count = 1,
        .supports_adaptive_resolution = true,
    };
  }

  core::Status configure(const hal::DecoderConfig& config) {
    if (config.width == 0 || config.height == 0) {
      return core::ErrorCode::invalid_argument;
    }
    const AVCodecID codec_id = codec_id_from_name(config.selected_capabilities.codec);
    if (codec_id == AV_CODEC_ID_NONE) {
      return core::ErrorCode::unsupported_format;
    }
    if (options_.strict_parameter_sets && config.parameter_sets.empty()) {
      return core::ErrorCode::missing_parameter_sets;
    }

    reset_session();

    const AVCodec* codec = avcodec_find_decoder(codec_id);
    if (codec == nullptr) {
      return core::ErrorCode::unsupported_format;
    }
    AVCodecContext* context = avcodec_alloc_context3(codec);
    if (context == nullptr) {
      return core::ErrorCode::decode_failed;
    }
    context_ = context;
    // 包时间戳统一为纳秒绝对时间；解码器输出沿用同一时间基。
    context_->pkt_timebase = kNanosecondsTimeBase;
    context_->get_format = select_planar_yuv;
    // 开启 FFmpeg 帧级 + 切片级多线程软解：自动模式下按核心数折半并限制在 [2, 6]，
    // 兼顾单轨吞吐与多轨并播时不造成过度线程争抢。
    const unsigned hw = std::thread::hardware_concurrency();
    const unsigned auto_threads = hw > 0 ? std::clamp(hw / 2U, 2U, 6U) : 2U;
    context_->thread_count = options_.thread_count > 0
                                 ? static_cast<int>(options_.thread_count)
                                 : static_cast<int>(auto_threads);
    context_->thread_type = FF_THREAD_FRAME | FF_THREAD_SLICE;

    if (!attach_extradata(*context_, config.parameter_sets)) {
      reset_session();
      return core::ErrorCode::decode_failed;
    }
    const int opened = avcodec_open2(context_, codec, nullptr);
    if (opened < 0) {
      log_error("avcodec_open2", opened);
      reset_session();
      return core::ErrorCode::decode_failed;
    }

    frame_ = av_frame_alloc();
    packet_ = av_packet_alloc();
    if (frame_ == nullptr || packet_ == nullptr) {
      reset_session();
      return core::ErrorCode::decode_failed;
    }

    output_color_ = config.output_color;
    has_parameter_sets_ = !config.parameter_sets.empty();
    configured_ = true;
    return {};
  }

  core::Status submit(const EncodedPacket& packet) {
    if (!configured_) {
      return core::ErrorCode::not_ready;
    }
    if (packet.data.empty() || packet.kind != StreamKind::video) {
      return core::ErrorCode::invalid_argument;
    }
    // 参数集只在关键帧处可能缺失；硬解后端同样要求先有 SPS/PPS，否则不许静默出空帧。
    if (packet.is_key_frame && !has_parameter_sets_) {
      if (!packet.contains_parameter_sets) {
        return core::ErrorCode::missing_parameter_sets;
      }
      has_parameter_sets_ = true;
    }

    if (packet.data.size() > static_cast<std::size_t>(std::numeric_limits<int>::max())) {
      return core::ErrorCode::invalid_argument;
    }

    PendingPacket pending;
    pending.pts = packet.pts;
    pending.dts = packet.dts;
    if (packet.bitstream_format == BitstreamFormat::annexb) {
      pending.data = packet.data;
      // 数据仍是零拷贝视图：持所有者引用直到该包被送入解码器。
      pending.owner = packet.owner;
    } else {
      // AVCC/HVCC 直接转码写入 AVPacket，省去中间 vector 分配与 retrieve 时的二次拷贝。
      AvPacketPtr pkt(av_packet_alloc());
      if (!pkt || av_new_packet(pkt.get(), static_cast<int>(packet.data.size())) < 0) {
        return core::ErrorCode::decode_failed;
      }
      if (!avcc_to_annexb_into(packet.data, pkt->data)) {
        return core::ErrorCode::invalid_argument;
      }
      pkt->pts = packet.pts.count();
      pkt->dts = packet.dts.count();
      pending.av_packet = std::move(pkt);
    }
    queue_.push_back(std::move(pending));
    return {};
  }

  core::Status signal_end_of_stream() {
    if (!configured_) {
      return core::ErrorCode::not_ready;
    }
    eos_signaled_ = true;
    return {};
  }

  core::Expected<hal::DecodedFrame> retrieve(const core::VideoToken& token) {
    if (!configured_) {
      return core::ErrorCode::not_ready;
    }
    if (token.cancelled()) {
      return core::ErrorCode::cancelled;
    }

    const auto started = std::chrono::steady_clock::now();
    for (;;) {
      const int received = avcodec_receive_frame(context_, frame_);
      if (received == 0) {
        core::Expected<hal::DecodedFrame> decoded = emit_frame(started);
        av_frame_unref(frame_);
        return decoded;
      }
      if (received == AVERROR_EOF) {
        return core::ErrorCode::container_eof;
      }
      if (received != AVERROR(EAGAIN)) {
        log_error("avcodec_receive_frame", received);
        return core::ErrorCode::decode_failed;
      }
      if (queue_.empty()) {
        if (eos_signaled_ && !eos_sent_) {
          // 排空解码器内部 DPB / 帧级多线程队列里残留的尾帧，避免片尾丢帧。
          const int sent = avcodec_send_packet(context_, nullptr);
          eos_sent_ = true;
          if (sent == AVERROR_EOF) {
            return core::ErrorCode::container_eof;
          }
          if (sent < 0 && sent != AVERROR(EAGAIN)) {
            log_error("avcodec_send_packet(drain)", sent);
            return core::ErrorCode::decode_failed;
          }
          continue;
        }
        // 同步驱动：没有帧可出时不挂起，由调用方继续提交包后再取。
        return core::ErrorCode::not_ready;
      }

      PendingPacket pending = std::move(queue_.front());
      queue_.pop_front();

      AVPacket* to_send = nullptr;
      if (pending.av_packet != nullptr) {
        to_send = pending.av_packet.get();
      } else {
        av_packet_unref(packet_);
        const int allocated = av_new_packet(packet_, static_cast<int>(pending.data.size()));
        if (allocated < 0) {
          log_error("av_new_packet", allocated);
          return core::ErrorCode::decode_failed;
        }
        std::memcpy(packet_->data, pending.data.data(), pending.data.size());
        packet_->pts = pending.pts.count();
        packet_->dts = pending.dts.count();
        to_send = packet_;
      }

      const int sent = avcodec_send_packet(context_, to_send);
      if (to_send == packet_) {
        av_packet_unref(packet_);
      }
      if (sent == AVERROR(EAGAIN)) {
        // 解码器未接收该包：放回队首，下一轮先取帧再重试，保证不丢包。
        queue_.push_front(std::move(pending));
        continue;
      }
      if (sent < 0) {
        log_error("avcodec_send_packet", sent);
        return core::ErrorCode::decode_failed;
      }
      last_submitted_pts_ = pending.pts;
    }
  }

  core::Status flush() {
    if (!configured_) {
      return {};
    }
    avcodec_flush_buffers(context_);
    queue_.clear();
    eos_signaled_ = false;
    eos_sent_ = false;
    return {};
  }

  std::chrono::nanoseconds latency() const noexcept { return latency_; }

  std::optional<YuvLayout> layout() const { return layout_; }

  core::Status copy_yuv(const core::FrameRef& frame, std::span<std::uint8_t> out) const {
    if (!layout_.has_value()) {
      return core::ErrorCode::not_ready;
    }
    if (!frame.valid()) {
      return core::ErrorCode::invalid_argument;
    }
    const std::size_t total = layout_->total_bytes();
    if (out.size() != total || frame.size() != total) {
      return core::ErrorCode::invalid_argument;
    }
    std::memcpy(out.data(), frame.payload(), total);
    return {};
  }

 private:
  struct PendingPacket {
    AvPacketPtr av_packet;                  // AVCC 转 AnnexB 时直接拥有 AVPacket
    std::span<const std::uint8_t> data;     // AnnexB 零拷贝视图
    std::shared_ptr<const void> owner;      // 未转换时保留原包的引用计数所有者
    std::chrono::nanoseconds pts{0};
    std::chrono::nanoseconds dts{0};
  };

  void reset_session() noexcept {
    queue_.clear();
    if (packet_ != nullptr) {
      av_packet_free(&packet_);
    }
    if (frame_ != nullptr) {
      av_frame_free(&frame_);
    }
    if (context_ != nullptr) {
      avcodec_free_context(&context_);
    }
    configured_ = false;
    has_parameter_sets_ = false;
    eos_signaled_ = false;
    eos_sent_ = false;
    layout_.reset();
    pool_.reset();
    cached_av_format_ = AV_PIX_FMT_NONE;
    cached_width_ = 0;
    cached_height_ = 0;
    std::fill(std::begin(cached_linesizes_), std::end(cached_linesizes_), 0);
    last_submitted_pts_ = std::chrono::nanoseconds{0};
  }

  core::Expected<hal::DecodedFrame> emit_frame(std::chrono::steady_clock::time_point started) {
    // 仅在分辨率或像素格式变化时重新计算布局并重建缓冲池，避免热路径每帧堆分配 vector。
    if (!pool_ || !layout_.has_value() || frame_->format != cached_av_format_ ||
        frame_->width != cached_width_ || frame_->height != cached_height_) {
      YuvFormat format = YuvFormat::yuv420p;
      if (!map_av_format(frame_->format, format)) {
        return core::ErrorCode::unsupported_format;
      }
      const YuvLayout current =
          make_yuv_layout(format, static_cast<std::uint32_t>(frame_->width),
                          static_cast<std::uint32_t>(frame_->height));
      if (current.width == 0 || current.height == 0 || current.plane_sizes.empty()) {
        return core::ErrorCode::decode_failed;
      }
      int linesizes[4] = {};
      if (av_image_fill_linesizes(linesizes, static_cast<AVPixelFormat>(frame_->format),
                                  frame_->width) < 0) {
        return core::ErrorCode::decode_failed;
      }
      layout_ = current;
      cached_av_format_ = frame_->format;
      cached_width_ = frame_->width;
      cached_height_ = frame_->height;
      std::copy(std::begin(linesizes), std::end(linesizes), std::begin(cached_linesizes_));
      // 保留上限设为 64（匹配 FrameReorderBuffer 倒放 60 帧预算），避免倒放切 GOP 时反复 malloc/free。
      pool_ = std::make_unique<core::FrameBufferPool>(
          core::byte_buffer_traits(layout_->total_bytes()), 64);
    }

    core::BufferHandle handle = pool_->acquire();
    if (!handle.valid()) {
      return core::ErrorCode::decode_failed;
    }
    copy_planes(*frame_, *layout_, cached_linesizes_, static_cast<std::uint8_t*>(handle.data()));

    hal::DecodedFrame decoded;
    decoded.frame = core::FrameRef(std::move(handle));
    decoded.pts = frame_pts();
    decoded.completion_fence = 0;  // 同步解码：立即完成
    // 优先保留调用方显式指定的 output_color_，未指定字段由码流 VUI（AVFrame）补全。
    const hal::ColorInfo frame_color = extract_av_color_info(
        frame_->color_primaries, frame_->color_trc, frame_->colorspace, frame_->color_range,
        static_cast<AVPixelFormat>(frame_->format));
    hal::ColorInfo color = merge_unspecified_color(output_color_, frame_color);
    if (color.bit_depth == hal::BitDepth::unknown) {
      color.bit_depth =
          layout_->format == YuvFormat::yuv420p10le ? hal::BitDepth::bit10 : hal::BitDepth::bit8;
    }
    decoded.color = color;
    decoded.width = layout_->width;
    decoded.height = layout_->height;
    switch (layout_->format) {
      case YuvFormat::yuv420p:
        decoded.pixel_format = hal::DecodedPixelFormat::yuv420p;
        break;
      case YuvFormat::yuv422p:
        decoded.pixel_format = hal::DecodedPixelFormat::yuv422p;
        break;
      case YuvFormat::yuv444p:
        decoded.pixel_format = hal::DecodedPixelFormat::yuv444p;
        break;
      case YuvFormat::nv12:
        decoded.pixel_format = hal::DecodedPixelFormat::nv12;
        break;
      case YuvFormat::yuv420p10le:
        decoded.pixel_format = hal::DecodedPixelFormat::yuv420p10le;
        break;
    }
    decoded.decode_latency = std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now() - started);
    latency_ = decoded.decode_latency;
    return decoded;
  }

  std::chrono::nanoseconds frame_pts() const noexcept {
    const std::int64_t timestamp = frame_->best_effort_timestamp != AV_NOPTS_VALUE
                                       ? frame_->best_effort_timestamp
                                       : frame_->pts;
    if (timestamp == AV_NOPTS_VALUE) {
      return last_submitted_pts_;
    }
    return std::chrono::nanoseconds{timestamp};
  }

  void log_error(const char* operation, int error) const {
    options_.tracer.logf(core::LogLevel::error, core::TraceContext{},
                         "decode: %s failed: %s", operation, error_text(error).c_str());
  }

  SoftDecoderOptions options_;
  bool configured_ = false;
  bool has_parameter_sets_ = false;
  bool eos_signaled_ = false;
  bool eos_sent_ = false;
  hal::ColorInfo output_color_;
  AVCodecContext* context_ = nullptr;
  AVFrame* frame_ = nullptr;
  AVPacket* packet_ = nullptr;
  std::deque<PendingPacket> queue_;
  std::optional<YuvLayout> layout_;
  std::unique_ptr<core::FrameBufferPool> pool_;
  int cached_av_format_ = AV_PIX_FMT_NONE;
  int cached_width_ = 0;
  int cached_height_ = 0;
  int cached_linesizes_[4] = {};
  std::chrono::nanoseconds latency_{0};
  std::chrono::nanoseconds last_submitted_pts_{0};
};

FFmpegSoftVideoDecoder::FFmpegSoftVideoDecoder(SoftDecoderOptions options)
    : impl_(std::make_unique<Impl>(std::move(options))) {}

FFmpegSoftVideoDecoder::~FFmpegSoftVideoDecoder() = default;

hal::DecoderCapabilities FFmpegSoftVideoDecoder::query_capabilities() const noexcept {
  return impl_->capabilities();
}

core::Status FFmpegSoftVideoDecoder::configure(const hal::DecoderConfig& config) {
  return impl_->configure(config);
}

core::Status FFmpegSoftVideoDecoder::submit_packet(const EncodedPacket& packet) {
  return impl_->submit(packet);
}

core::Task<core::Expected<hal::DecodedFrame>> FFmpegSoftVideoDecoder::retrieve(
    const core::VideoToken& token) {
  co_return impl_->retrieve(token);
}

core::Status FFmpegSoftVideoDecoder::signal_end_of_stream() {
  return impl_->signal_end_of_stream();
}

core::Status FFmpegSoftVideoDecoder::flush() { return impl_->flush(); }

std::chrono::nanoseconds FFmpegSoftVideoDecoder::latency() const noexcept {
  return impl_->latency();
}

std::optional<YuvLayout> FFmpegSoftVideoDecoder::layout() const { return impl_->layout(); }

core::Status FFmpegSoftVideoDecoder::copy_yuv(const core::FrameRef& frame,
                                             std::span<std::uint8_t> out) const {
  return impl_->copy_yuv(frame, out);
}

}  // namespace mediaflow::ffmpeg
