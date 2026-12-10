// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#include "mediaflow/ffmpeg/audio_encoder.hpp"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <deque>
#include <limits>
#include <string>
#include <utility>
#include <vector>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/channel_layout.h>
#include <libavutil/error.h>
#include <libavutil/frame.h>
#include <libavutil/mathematics.h>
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

std::chrono::nanoseconds to_nanoseconds(std::int64_t timestamp,
                                        const AVRational& time_base) noexcept {
  if (timestamp == AV_NOPTS_VALUE) {
    return std::chrono::nanoseconds{0};
  }
  return std::chrono::nanoseconds{av_rescale_q(timestamp, time_base, kNanosecondsTimeBase)};
}

}  // namespace

class AudioEncoder::Impl {
 public:
  explicit Impl(AudioEncoderOptions options) : options_(std::move(options)) {}
  ~Impl() { close(); }

  core::Status configure(const AudioEncoderConfig& config, const core::TokenContext& context) {
    close();
    if (config.sample_rate == 0 || config.channel_count == 0 || config.bitrate == 0 ||
        config.sample_rate > static_cast<std::uint32_t>(std::numeric_limits<int>::max()) ||
        config.channel_count > static_cast<std::uint32_t>(std::numeric_limits<int>::max()) ||
        config.bitrate > static_cast<std::uint32_t>(std::numeric_limits<int>::max())) {
      return core::ErrorCode::invalid_argument;
    }
    if (config.input_format != SampleFormat::f32_interleaved) {
      return core::ErrorCode::audio_encode_config_unsupported;
    }

    const AVCodec* codec = avcodec_find_encoder(AV_CODEC_ID_AAC);
    if (codec == nullptr) {
      return core::ErrorCode::audio_encode_config_unsupported;
    }
    context_ = avcodec_alloc_context3(codec);
    if (context_ == nullptr) {
      return core::ErrorCode::audio_encode_failed;
    }
    context_->sample_fmt = AV_SAMPLE_FMT_FLTP;
    context_->sample_rate = static_cast<int>(config.sample_rate);
    context_->bit_rate = static_cast<std::int64_t>(config.bitrate);
    context_->time_base = AVRational{1, context_->sample_rate};
    context_->pkt_timebase = context_->time_base;
    context_->profile = AV_PROFILE_AAC_LOW;
    context_->thread_count = 1;
    context_->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;
    av_channel_layout_default(&context_->ch_layout, static_cast<int>(config.channel_count));

    const int opened = avcodec_open2(context_, codec, nullptr);
    if (opened < 0) {
      log_error("avcodec_open2", opened, context);
      close();
      return core::ErrorCode::audio_encode_config_unsupported;
    }
    frame_ = av_frame_alloc();
    packet_ = av_packet_alloc();
    if (frame_ == nullptr || packet_ == nullptr || context_->frame_size <= 0) {
      close();
      return core::ErrorCode::audio_encode_failed;
    }

    if (context_->extradata != nullptr && context_->extradata_size > 0) {
      extradata_.assign(context_->extradata,
                        context_->extradata + context_->extradata_size);
    }
    config_ = config;
    configured_ = true;
    return {};
  }

  core::Expected<hal::AudioStreamParams> stream_params() const {
    if (!configured_) {
      return core::ErrorCode::not_ready;
    }
    hal::AudioStreamParams params;
    params.codec = hal::AudioCodec::aac;
    params.sample_rate = config_.sample_rate;
    params.channel_count = config_.channel_count;
    params.extradata = extradata_;
    params.frame_duration = std::chrono::nanoseconds{
        static_cast<std::int64_t>(context_->frame_size) * 1'000'000'000LL /
        context_->sample_rate};
    return params;
  }

  core::Status submit(std::span<const float> samples, std::size_t frames,
                      const core::TokenContext& context) {
    if (!configured_) {
      return core::ErrorCode::not_ready;
    }
    if (flushed_ || frames == 0 ||
        frames > std::numeric_limits<std::size_t>::max() / config_.channel_count) {
      return core::ErrorCode::invalid_argument;
    }
    const std::size_t required = frames * config_.channel_count;
    if (samples.size() < required) {
      return core::ErrorCode::invalid_argument;
    }

    std::size_t consumed = 0;
    while (consumed < frames) {
      const std::size_t chunk =
          std::min(frames - consumed, static_cast<std::size_t>(context_->frame_size));
      const core::Status sent = send_chunk(
          samples.subspan(consumed * config_.channel_count, chunk * config_.channel_count), chunk,
          context);
      if (!sent.ok()) {
        return sent;
      }
      consumed += chunk;
    }
    return {};
  }

  core::Expected<EncodedPacket> next_packet(const core::TokenContext& context) {
    if (!configured_) {
      return core::ErrorCode::not_ready;
    }
    if (packets_.empty()) {
      const core::Status received = receive_available(context);
      if (!received.ok()) {
        return received.error();
      }
    }
    if (!packets_.empty()) {
      EncodedPacket packet = std::move(packets_.front());
      packets_.pop_front();
      return packet;
    }
    return flushed_ ? core::ErrorCode::container_eof : core::ErrorCode::not_ready;
  }

  core::Status flush(const core::TokenContext& context) {
    if (!configured_) {
      return core::ErrorCode::not_ready;
    }
    if (flushed_) {
      return {};
    }
    for (;;) {
      const int sent = avcodec_send_frame(context_, nullptr);
      if (sent == AVERROR(EAGAIN)) {
        const core::Status received = receive_available(context);
        if (!received.ok()) {
          return received;
        }
        continue;
      }
      if (sent < 0 && sent != AVERROR_EOF) {
        log_error("avcodec_send_frame(flush)", sent, context);
        return core::ErrorCode::audio_encode_failed;
      }
      break;
    }
    flushed_ = true;
    return receive_available(context);
  }

  core::Status reset(const core::TokenContext& context) noexcept {
    if (!configured_) {
      return core::ErrorCode::not_ready;
    }
    const AudioEncoderConfig config = config_;
    return configure(config, context);
  }

  void close() noexcept {
    packets_.clear();
    extradata_.clear();
    if (frame_ != nullptr) {
      av_frame_free(&frame_);
    }
    if (packet_ != nullptr) {
      av_packet_free(&packet_);
    }
    if (context_ != nullptr) {
      avcodec_free_context(&context_);
    }
    config_ = AudioEncoderConfig{};
    submitted_samples_ = 0;
    configured_ = false;
    flushed_ = false;
  }

#if defined(MEDIAFLOW_AUDIO_ENCODER_TESTING)
  void corrupt_context_for_test() noexcept {
    if (context_ != nullptr) {
      av_channel_layout_uninit(&context_->ch_layout);
    }
  }
#endif

 private:
  core::Status send_chunk(std::span<const float> samples, std::size_t frames,
                          const core::TokenContext& context) {
    av_frame_unref(frame_);
    frame_->format = AV_SAMPLE_FMT_FLTP;
    frame_->sample_rate = context_->sample_rate;
    frame_->nb_samples = static_cast<int>(frames);
    frame_->pts = static_cast<std::int64_t>(submitted_samples_);
    const int layout = av_channel_layout_copy(&frame_->ch_layout, &context_->ch_layout);
    if (layout < 0) {
      log_error("av_channel_layout_copy", layout, context);
      return core::ErrorCode::audio_encode_failed;
    }
    const int allocated = av_frame_get_buffer(frame_, 0);
    if (allocated < 0) {
      log_error("av_frame_get_buffer", allocated, context);
      return core::ErrorCode::audio_encode_failed;
    }

    // FFmpeg 原生 AAC 输入是 FLTP；在库边界把调用方的交错样本拆到各声道平面。
    for (std::size_t frame = 0; frame < frames; ++frame) {
      for (std::size_t channel = 0; channel < config_.channel_count; ++channel) {
        auto* plane = reinterpret_cast<float*>(frame_->data[channel]);
        plane[frame] = samples[frame * config_.channel_count + channel];
      }
    }

    for (;;) {
      const int sent = avcodec_send_frame(context_, frame_);
      if (sent == AVERROR(EAGAIN)) {
        const core::Status received = receive_available(context);
        if (!received.ok()) {
          return received;
        }
        continue;
      }
      if (sent < 0) {
        log_error("avcodec_send_frame", sent, context);
        av_frame_unref(frame_);
        return core::ErrorCode::audio_encode_failed;
      }
      break;
    }
    submitted_samples_ += frames;
    av_frame_unref(frame_);
    return receive_available(context);
  }

  core::Status receive_available(const core::TokenContext& context) {
    for (;;) {
      const int received = avcodec_receive_packet(context_, packet_);
      if (received == AVERROR(EAGAIN) || received == AVERROR_EOF) {
        return {};
      }
      if (received < 0) {
        log_error("avcodec_receive_packet", received, context);
        return core::ErrorCode::audio_encode_failed;
      }

      auto adopted = adopt_native_packet(packet_);
      if (!adopted) {
        av_packet_unref(packet_);
        return adopted.error();
      }
      EncodedPacket packet = std::move(adopted).value();
      packet.kind = StreamKind::audio;
      packet.pts = to_nanoseconds(packet_->pts, context_->time_base);
      packet.dts = to_nanoseconds(packet_->dts, context_->time_base);
      packet.is_key_frame = (packet_->flags & AV_PKT_FLAG_KEY) != 0;
      packets_.push_back(std::move(packet));
      av_packet_unref(packet_);
    }
  }

  void log_error(const char* operation, int error, const core::TokenContext& context) const {
    options_.tracer.logf(core::LogLevel::error, core::TraceContext::from_context(context),
                         "audio encode: %s failed: %s", operation, error_text(error).c_str());
  }

  AudioEncoderOptions options_;
  AudioEncoderConfig config_;
  bool configured_ = false;
  bool flushed_ = false;
  std::size_t submitted_samples_ = 0;
  AVCodecContext* context_ = nullptr;
  AVFrame* frame_ = nullptr;
  AVPacket* packet_ = nullptr;
  std::deque<EncodedPacket> packets_;
  std::vector<std::uint8_t> extradata_;
};

AudioEncoder::AudioEncoder(AudioEncoderOptions options)
    : impl_(std::make_unique<Impl>(std::move(options))) {}

AudioEncoder::~AudioEncoder() = default;

core::Status AudioEncoder::configure(const AudioEncoderConfig& config,
                                     const core::TokenContext& context) {
  return impl_->configure(config, context);
}

core::Expected<hal::AudioStreamParams> AudioEncoder::stream_params() const {
  return impl_->stream_params();
}

core::Status AudioEncoder::submit(std::span<const float> samples, std::size_t frames,
                                  const core::TokenContext& context) {
  return impl_->submit(samples, frames, context);
}

core::Expected<EncodedPacket> AudioEncoder::next_packet(const core::TokenContext& context) {
  return impl_->next_packet(context);
}

core::Status AudioEncoder::flush(const core::TokenContext& context) { return impl_->flush(context); }

core::Status AudioEncoder::reset(const core::TokenContext& context) noexcept {
  return impl_->reset(context);
}

void AudioEncoder::close() noexcept { impl_->close(); }

#if defined(MEDIAFLOW_AUDIO_ENCODER_TESTING)
void AudioEncoder::corrupt_context_for_test() noexcept { impl_->corrupt_context_for_test(); }
#endif

}  // namespace mediaflow::ffmpeg
