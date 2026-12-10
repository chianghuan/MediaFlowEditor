// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#include "mediaflow/ffmpeg/soft_audio_decoder.hpp"

#include <cstring>
#include <deque>
#include <limits>
#include <string>
#include <string_view>
#include <utility>

#include "mediaflow/core/runtime/buffer_pool.hpp"

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/channel_layout.h>
#include <libavutil/error.h>
#include <libavutil/frame.h>
#include <libavutil/samplefmt.h>
}

namespace mediaflow::ffmpeg {
namespace {

constexpr AVRational kNanosecondsTimeBase{1, 1'000'000'000};

std::string error_text(int error) {
  char buffer[AV_ERROR_MAX_STRING_SIZE] = {};
  av_strerror(error, buffer, sizeof(buffer));
  return std::string(buffer);
}

AVCodecID codec_id_from_name(std::string_view name) noexcept {
  if (name == "mp3" || name == "mp3float") {
    return AV_CODEC_ID_MP3;
  }
  if (name == "aac") {
    return AV_CODEC_ID_AAC;
  }
  return AV_CODEC_ID_NONE;
}

// 音频附属数据（ASC）原样拼接；不添加起始码。
bool attach_extradata(AVCodecContext& context,
                      const std::vector<std::span<const std::uint8_t>>& sets) {
  std::size_t total = 0;
  for (const auto& set : sets) {
    total += set.size();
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
    if (!set.empty()) {
      std::memcpy(buffer + offset, set.data(), set.size());
      offset += set.size();
    }
  }
  context.extradata = buffer;
  context.extradata_size = static_cast<int>(total);
  return true;
}

}  // namespace

class FFmpegSoftAudioDecoder::Impl {
 public:
  explicit Impl(SoftAudioDecoderOptions options) : options_(std::move(options)) {}
  ~Impl() { reset_session(); }

  core::Status configure(const SoftAudioDecoderConfig& config) {
    if (config.codec.empty()) {
      return core::ErrorCode::invalid_argument;
    }
    const AVCodecID codec_id = codec_id_from_name(config.codec);
    if (codec_id == AV_CODEC_ID_NONE) {
      return core::ErrorCode::unsupported_format;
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
    // 包时间戳为纳秒绝对时间；输出帧沿用同一时间基。
    context_->pkt_timebase = kNanosecondsTimeBase;
    context_->request_sample_fmt = AV_SAMPLE_FMT_FLTP;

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
    configured_ = true;
    return {};
  }

  core::Status submit(const EncodedPacket& packet) {
    if (!configured_) {
      return core::ErrorCode::not_ready;
    }
    if (packet.data.empty() || packet.kind != StreamKind::audio) {
      return core::ErrorCode::invalid_argument;
    }
    if (packet.data.size() > static_cast<std::size_t>(std::numeric_limits<int>::max())) {
      return core::ErrorCode::invalid_argument;
    }

    PendingPacket pending;
    pending.pts = packet.pts;
    pending.dts = packet.dts;
    pending.data = packet.data;
    // 数据是零拷贝视图：持所有者引用直到该包被送入解码器。
    pending.owner = packet.owner;
    queue_.push_back(std::move(pending));
    return {};
  }

  core::Expected<PcmBlock> retrieve(const core::TokenContext& context) {
    if (!configured_) {
      return core::ErrorCode::not_ready;
    }
    if (context.cancelled()) {
      return core::ErrorCode::cancelled;
    }

    for (;;) {
      const int received = avcodec_receive_frame(context_, frame_);
      if (received == 0) {
        if (frame_->nb_samples <= 0) {
          // 某些编码在流边界给出空帧，跳过并继续取下一帧。
          av_frame_unref(frame_);
          continue;
        }
        core::Expected<PcmBlock> block = emit_block();
        av_frame_unref(frame_);
        return block;
      }
      if (received == AVERROR_EOF) {
        return core::ErrorCode::container_eof;
      }
      if (received != AVERROR(EAGAIN)) {
        log_error("avcodec_receive_frame", received);
        return core::ErrorCode::decode_failed;
      }
      if (queue_.empty()) {
        // 同步驱动：没有数据可出时不挂起，由调用方继续提交包后再取。
        return core::ErrorCode::not_ready;
      }

      PendingPacket pending = std::move(queue_.front());
      queue_.pop_front();
      av_packet_unref(packet_);
      const int allocated = av_new_packet(packet_, static_cast<int>(pending.data.size()));
      if (allocated < 0) {
        log_error("av_new_packet", allocated);
        return core::ErrorCode::decode_failed;
      }
      std::memcpy(packet_->data, pending.data.data(), pending.data.size());
      packet_->pts = pending.pts.count();
      packet_->dts = pending.dts.count();

      const int sent = avcodec_send_packet(context_, packet_);
      av_packet_unref(packet_);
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
    return {};
  }

 private:
  struct PendingPacket {
    std::span<const std::uint8_t> data;
    std::shared_ptr<const void> owner;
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
    pool_.reset();
    capacity_bytes_ = 0;
    last_submitted_pts_ = std::chrono::nanoseconds{0};
  }

  core::Expected<PcmBlock> emit_block() {
    if (frame_->format != AV_SAMPLE_FMT_FLTP) {
      // 不做隐式格式转换：需要转换时由调用方接 SampleConverter。
      return core::ErrorCode::unsupported_format;
    }
    const int channels = frame_->ch_layout.nb_channels;
    const int sample_rate = frame_->sample_rate > 0 ? frame_->sample_rate : context_->sample_rate;
    if (channels <= 0 || sample_rate <= 0) {
      return core::ErrorCode::decode_failed;
    }
    const std::size_t frame_count = static_cast<std::size_t>(frame_->nb_samples);
    const std::size_t required = static_cast<std::size_t>(channels) * frame_count * sizeof(float);

    if (!pool_ || capacity_bytes_ < required) {
      // 块长随编码帧长变化（MP3 尾帧更短），池按见过的最大块扩容并复用。
      capacity_bytes_ = required;
      pool_ = std::make_unique<core::FrameBufferPool>(core::byte_buffer_traits(capacity_bytes_));
    }
    core::BufferHandle handle = pool_->acquire();
    if (!handle.valid()) {
      return core::ErrorCode::decode_failed;
    }
    auto* destination = static_cast<float*>(handle.data());
    for (int channel = 0; channel < channels; ++channel) {
      if (frame_->data[channel] == nullptr) {
        return core::ErrorCode::decode_failed;
      }
      std::memcpy(destination + static_cast<std::size_t>(channel) * frame_count,
                  frame_->data[channel], frame_count * sizeof(float));
    }

    PcmBlock block;
    block.samples = core::FrameRef(std::move(handle));
    block.sample_rate = static_cast<std::uint32_t>(sample_rate);
    block.channel_count = static_cast<std::uint32_t>(channels);
    block.frame_count = frame_count;
    block.pts = frame_pts();
    return block;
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
                         "audio decode: %s failed: %s", operation, error_text(error).c_str());
  }

  SoftAudioDecoderOptions options_;
  bool configured_ = false;
  AVCodecContext* context_ = nullptr;
  AVFrame* frame_ = nullptr;
  AVPacket* packet_ = nullptr;
  std::deque<PendingPacket> queue_;
  std::unique_ptr<core::FrameBufferPool> pool_;
  std::size_t capacity_bytes_ = 0;
  std::chrono::nanoseconds last_submitted_pts_{0};
};

FFmpegSoftAudioDecoder::FFmpegSoftAudioDecoder(SoftAudioDecoderOptions options)
    : impl_(std::make_unique<Impl>(std::move(options))) {}

FFmpegSoftAudioDecoder::~FFmpegSoftAudioDecoder() = default;

core::Status FFmpegSoftAudioDecoder::configure(const SoftAudioDecoderConfig& config) {
  return impl_->configure(config);
}

core::Status FFmpegSoftAudioDecoder::submit_packet(const EncodedPacket& packet) {
  return impl_->submit(packet);
}

core::Task<core::Expected<PcmBlock>> FFmpegSoftAudioDecoder::retrieve(const core::TokenContext& context) {
  co_return impl_->retrieve(context);
}

core::Status FFmpegSoftAudioDecoder::flush() { return impl_->flush(); }

}  // namespace mediaflow::ffmpeg
