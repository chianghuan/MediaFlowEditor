// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#include "mediaflow/ffmpeg/sample_converter.hpp"

extern "C" {
#include <libavutil/channel_layout.h>
#include <libavutil/samplefmt.h>
#include <libswresample/swresample.h>
}

namespace mediaflow::ffmpeg {
namespace {

// 转换在实时回调路径上使用，平面指针数组放在栈上，因此限制声道数。
constexpr std::uint32_t kMaxChannels = 32;

AVSampleFormat av_format_of(SampleFormat format) noexcept {
  return format == SampleFormat::f32_planar ? AV_SAMPLE_FMT_FLTP : AV_SAMPLE_FMT_FLT;
}

}  // namespace

class SampleConverter::Impl {
 public:
  ~Impl() { release(); }

  core::Status configure(SampleFormat in_format, std::uint32_t in_rate,
                         std::uint32_t in_channels, SampleFormat out_format,
                         std::uint32_t out_rate, std::uint32_t out_channels) {
    if (in_rate == 0 || out_rate == 0 || in_channels == 0 || out_channels == 0) {
      return core::ErrorCode::invalid_argument;
    }
    if (in_channels > kMaxChannels || out_channels > kMaxChannels) {
      return core::ErrorCode::invalid_argument;
    }

    release();

    AVChannelLayout in_layout{};
    AVChannelLayout out_layout{};
    av_channel_layout_default(&in_layout, static_cast<int>(in_channels));
    av_channel_layout_default(&out_layout, static_cast<int>(out_channels));

    SwrContext* context = nullptr;
    const int allocated = swr_alloc_set_opts2(
        &context, &out_layout, av_format_of(out_format), static_cast<int>(out_rate),
        &in_layout, av_format_of(in_format), static_cast<int>(in_rate), 0, nullptr);
    av_channel_layout_uninit(&in_layout);
    av_channel_layout_uninit(&out_layout);
    if (allocated < 0 || context == nullptr) {
      if (context != nullptr) {
        swr_free(&context);
      }
      return core::ErrorCode::audio_failed;
    }

    swr_ = context;
    const int initialized = swr_init(swr_);
    if (initialized < 0) {
      release();
      return core::ErrorCode::audio_failed;
    }

    in_format_ = in_format;
    out_format_ = out_format;
    in_rate_ = in_rate;
    out_rate_ = out_rate;
    in_channels_ = in_channels;
    out_channels_ = out_channels;
    configured_ = true;
    return {};
  }

  core::Expected<std::size_t> convert(std::span<const float> in, std::size_t in_frames,
                                      std::span<float> out, std::size_t out_capacity) {
    if (!configured_) {
      return core::ErrorCode::not_ready;
    }
    if (in_frames == 0) {
      return std::size_t{0};
    }
    if (out_capacity == 0) {
      return core::ErrorCode::invalid_argument;
    }
    if (in.size() < in_frames * in_channels_) {
      return core::ErrorCode::invalid_argument;
    }
    if (out.size() < out_capacity * out_channels_) {
      return core::ErrorCode::invalid_argument;
    }
    if (in_frames > static_cast<std::size_t>(INT32_MAX) ||
        out_capacity > static_cast<std::size_t>(INT32_MAX)) {
      return core::ErrorCode::invalid_argument;
    }

    const std::uint8_t* in_planes[kMaxChannels] = {};
    if (in_format_ == SampleFormat::f32_planar) {
      for (std::uint32_t channel = 0; channel < in_channels_; ++channel) {
        in_planes[channel] =
            reinterpret_cast<const std::uint8_t*>(in.data() + channel * in_frames);
      }
    } else {
      in_planes[0] = reinterpret_cast<const std::uint8_t*>(in.data());
    }

    std::uint8_t* out_planes[kMaxChannels] = {};
    if (out_format_ == SampleFormat::f32_planar) {
      for (std::uint32_t channel = 0; channel < out_channels_; ++channel) {
        out_planes[channel] =
            reinterpret_cast<std::uint8_t*>(out.data() + channel * out_capacity);
      }
    } else {
      out_planes[0] = reinterpret_cast<std::uint8_t*>(out.data());
    }

    const int produced = swr_convert(swr_, out_planes, static_cast<int>(out_capacity),
                                     in_planes, static_cast<int>(in_frames));
    if (produced < 0) {
      return core::ErrorCode::audio_failed;
    }
    return static_cast<std::size_t>(produced);
  }

  std::size_t max_output_frames(std::size_t in_frames) const noexcept {
    if (!configured_ || in_rate_ == 0) {
      return 0;
    }
    const std::uint64_t numerator =
        static_cast<std::uint64_t>(in_frames) * out_rate_ + in_rate_ - 1;
    return static_cast<std::size_t>(numerator / in_rate_) + 2;
  }

  core::Status reset() noexcept {
    if (!configured_) {
      return {};
    }
    // swr_close + swr_init 丢弃内部滤波历史，等价于一次全新启动。
    swr_close(swr_);
    const int result = swr_init(swr_);
    if (result < 0) {
      return core::ErrorCode::audio_failed;
    }
    return {};
  }

 private:
  void release() noexcept {
    if (swr_ != nullptr) {
      swr_free(&swr_);
    }
    configured_ = false;
  }

  SwrContext* swr_ = nullptr;
  SampleFormat in_format_ = SampleFormat::f32_planar;
  SampleFormat out_format_ = SampleFormat::f32_planar;
  std::uint32_t in_rate_ = 0;
  std::uint32_t out_rate_ = 0;
  std::uint32_t in_channels_ = 0;
  std::uint32_t out_channels_ = 0;
  bool configured_ = false;
};

SampleConverter::SampleConverter() : impl_(std::make_unique<Impl>()) {}

SampleConverter::~SampleConverter() = default;

core::Status SampleConverter::configure(SampleFormat in_format, std::uint32_t in_rate,
                                        std::uint32_t in_channels, SampleFormat out_format,
                                        std::uint32_t out_rate, std::uint32_t out_channels) {
  return impl_->configure(in_format, in_rate, in_channels, out_format, out_rate, out_channels);
}

core::Expected<std::size_t> SampleConverter::convert(std::span<const float> in,
                                                    std::size_t in_frames,
                                                    std::span<float> out,
                                                    std::size_t out_capacity) {
  return impl_->convert(in, in_frames, out, out_capacity);
}

std::size_t SampleConverter::max_output_frames(std::size_t in_frames) const noexcept {
  return impl_->max_output_frames(in_frames);
}

core::Status SampleConverter::reset() noexcept { return impl_->reset(); }

}  // namespace mediaflow::ffmpeg
