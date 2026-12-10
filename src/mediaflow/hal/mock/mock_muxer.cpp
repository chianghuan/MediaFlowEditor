// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#include "mediaflow/hal/mock/mock_muxer.hpp"

namespace mediaflow::hal {

core::Status MockMuxer::open(const std::string& path, std::string_view format,
                              std::span<const StreamParams> streams,
                              const MuxOptions& options) {
  if (path.empty() || format.empty() || streams.empty()) {
    return core::ErrorCode::invalid_argument;
  }
  if (opened_) return core::ErrorCode::invalid_argument;  // 调用方应先 close

  std::vector<StreamState> states;
  states.reserve(streams.size());
  for (const StreamParams& params : streams) {
    switch (params.kind) {
      case StreamKind::video:
        if (params.video.width == 0 || params.video.height == 0) {
          return core::ErrorCode::invalid_argument;
        }
        break;
      case StreamKind::audio:
        if (params.audio.sample_rate == 0 || params.audio.channel_count == 0) {
          return core::ErrorCode::invalid_argument;
        }
        break;
      default:
        return core::ErrorCode::invalid_argument;  // 首版只封装视频/音频
    }
    StreamState state;
    state.kind = params.kind;
    states.push_back(state);
  }

  streams_ = std::move(states);
  options_ = options;
  opened_ = true;
  header_written_ = false;
  trailer_written_ = false;
  return {};
}

core::Status MockMuxer::write_header() {
  if (!opened_) return core::ErrorCode::not_ready;
  if (header_written_) return core::ErrorCode::invalid_argument;
  header_written_ = true;
  return {};
}

core::Status MockMuxer::submit_packet(const EncodedPacket& packet) {
  if (!opened_ || !header_written_ || trailer_written_) return core::ErrorCode::not_ready;
  if (packet.stream_index >= streams_.size()) return core::ErrorCode::invalid_argument;

  StreamState& state = streams_[packet.stream_index];
  if (state.has_last_pts && packet.pts <= state.last_pts) {
    // 容器层实现会把它映射为 mux_pts_not_monotonic。
    return core::ErrorCode::invalid_argument;
  }
  state.has_last_pts = true;
  state.last_pts = packet.pts;
  ++state.packet_count;
  return {};
}

core::Status MockMuxer::write_trailer() {
  if (!opened_ || !header_written_) return core::ErrorCode::not_ready;
  if (trailer_written_) return core::ErrorCode::invalid_argument;
  trailer_written_ = true;
  return {};
}

void MockMuxer::close() noexcept {
  opened_ = false;
  header_written_ = false;
  trailer_written_ = false;
  streams_.clear();
}

std::size_t MockMuxer::packet_count(std::uint8_t stream_index) const noexcept {
  if (stream_index >= streams_.size()) return 0;
  return streams_[stream_index].packet_count;
}

std::chrono::nanoseconds MockMuxer::last_pts(std::uint8_t stream_index) const noexcept {
  if (stream_index >= streams_.size()) return std::chrono::nanoseconds{0};
  return streams_[stream_index].last_pts;
}

}  // namespace mediaflow::hal
