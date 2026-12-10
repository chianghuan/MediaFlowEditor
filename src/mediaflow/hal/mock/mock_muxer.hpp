// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#pragma once

// mock 封装器：不写真实文件，只记录每流提交顺序与选项，用于验证封装契约。
//
// 验证点：
//   - 按流严格递增（同一流重复/回退的 pts 被拒绝）；
//   - 跨流不要求全局有序（音视频同一时间戳不被误拒）；
//   - 生命周期顺序（未写头/未 open 时拒绝；trailer 后拒绝）；
//   - 交错选项在 open 时固定。
//
// 该头只属于 mediaflow_hal_mock，不属于平台无关接口面。

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "mediaflow/core/error.hpp"
#include "mediaflow/hal/encoded_packet.hpp"
#include "mediaflow/hal/muxer.hpp"

namespace mediaflow::hal {

class MockMuxer final : public IMuxer {
 public:
  // ─── IMuxer ───
  core::Status open(const std::string& path, std::string_view format,
                    std::span<const StreamParams> streams,
                    const MuxOptions& options = {}) override;
  core::Status write_header() override;
  core::Status submit_packet(const EncodedPacket& packet) override;
  core::Status write_trailer() override;
  void close() noexcept override;

  // ─── mock 诊断 ───
  bool opened() const noexcept { return opened_; }
  bool header_written() const noexcept { return header_written_; }
  bool trailer_written() const noexcept { return trailer_written_; }
  bool interleave() const noexcept { return options_.interleave; }
  std::size_t stream_count() const noexcept { return streams_.size(); }
  std::size_t packet_count(std::uint8_t stream_index) const noexcept;
  std::chrono::nanoseconds last_pts(std::uint8_t stream_index) const noexcept;

 private:
  struct StreamState {
    StreamKind kind = StreamKind::video;
    bool has_last_pts = false;
    std::chrono::nanoseconds last_pts{0};
    std::size_t packet_count = 0;
  };

  bool opened_ = false;
  bool header_written_ = false;
  bool trailer_written_ = false;
  MuxOptions options_;
  std::vector<StreamState> streams_;
};

}  // namespace mediaflow::hal
