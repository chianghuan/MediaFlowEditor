// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#include "mediaflow/hal/mock/mock_video_encoder.hpp"

#include <array>
#include <cstdint>
#include <span>

namespace mediaflow::hal {

namespace {

constexpr VideoEncoderCapabilities kMockCapabilities{
    .codec = VideoCodec::h264,
    .max_width = 3840,
    .max_height = 2160,
    .max_session_count = 4,
    .supports_hdr = false,
};

// 占位码流：一个 AnnexB 起始码 + 关键帧 NAL 头。内容不参与解码。
constexpr std::array<std::uint8_t, 5> kMockPayload{0x00, 0x00, 0x00, 0x01, 0x65};
constexpr std::array<std::uint8_t, 4> kMockSps{0x67, 0x42, 0x00, 0x1E};
constexpr std::array<std::uint8_t, 4> kMockPps{0x68, 0xCE, 0x3C, 0x80};

constexpr std::uint32_t kKeyFrameInterval = 30;

std::span<const std::uint8_t> as_span(const auto& array) {
  return std::span<const std::uint8_t>(array.data(), array.size());
}

}  // namespace

MockVideoEncoder::MockVideoEncoder(std::chrono::nanoseconds fixed_latency)
    : fixed_latency_(fixed_latency) {}

VideoEncoderCapabilities MockVideoEncoder::query_capabilities() const noexcept {
  return kMockCapabilities;
}

core::Status MockVideoEncoder::configure(const VideoEncoderConfig& config) {
  if (config.width == 0 || config.height == 0 || config.fps_numerator == 0 ||
      config.fps_denominator == 0) {
    return core::ErrorCode::invalid_argument;
  }
  if (config.codec != kMockCapabilities.codec || config.width > kMockCapabilities.max_width ||
      config.height > kMockCapabilities.max_height) {
    return core::ErrorCode::unsupported_format;
  }

  config_ = config;
  configured_ = true;
  pending_.clear();
  submitted_count_ = 0;
  return {};
}

core::Status MockVideoEncoder::submit_frame(const core::FrameRef& frame,
                                            std::chrono::nanoseconds pts) {
  if (!configured_) return core::ErrorCode::not_ready;
  if (!frame.valid()) return core::ErrorCode::invalid_argument;

  const bool key_frame = (submitted_count_ % kKeyFrameInterval) == 0;

  EncodedPacket packet;
  packet.data = as_span(kMockPayload);
  packet.pts = pts;
  packet.stream_index = 0;
  packet.kind = StreamKind::video;
  packet.is_key_frame = key_frame;
  packet.contains_parameter_sets = key_frame;

  pending_.push_back(packet);
  ++submitted_count_;
  return {};
}

core::Task<core::Expected<EncodedPacket>> MockVideoEncoder::retrieve_packet() {
  if (!configured_) {
    co_return core::Expected<EncodedPacket>(core::ErrorCode::not_ready);
  }
  if (pending_.empty()) {
    co_return core::Expected<EncodedPacket>(core::ErrorCode::invalid_argument);
  }

  EncodedPacket packet = pending_.front();
  pending_.pop_front();
  ++packet_count_;
  co_return packet;
}

core::Status MockVideoEncoder::flush() {
  if (!configured_) return core::ErrorCode::not_ready;
  // mock 不做内部缓冲：提交即产出，flush 无需额外动作。
  return {};
}

std::chrono::nanoseconds MockVideoEncoder::latency() const noexcept { return fixed_latency_; }

VideoStreamParams MockVideoEncoder::stream_params() const {
  VideoStreamParams params;
  if (!configured_) return params;

  params.codec = config_.codec;
  params.width = config_.width;
  params.height = config_.height;
  params.frame_duration = std::chrono::nanoseconds(
      1'000'000'000LL * static_cast<std::int64_t>(config_.fps_denominator) /
      static_cast<std::int64_t>(config_.fps_numerator));
  params.parameter_sets = {as_span(kMockSps), as_span(kMockPps)};
  params.color = config_.input_color;
  return params;
}

}  // namespace mediaflow::hal
