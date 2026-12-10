// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#pragma once

// mock 视频编码器：不产生真实码流，只按提交顺序产出占位压缩包。
//
// 用途：验证 IVideoEncoder 契约——
//   - 未 configure 时 submit/retrieve 返回 not_ready；
//   - 已接受的帧不丢失、不合并，pts 原样透传；
//   - 每个关键帧携带参数集，stream_params() 与 configure 一致；
//   - flush 不吞掉已接受的帧（mock 无内部缓冲，直接返回成功）。
//
// 该头只属于 mediaflow_hal_mock，不属于平台无关接口面。

#include <chrono>
#include <cstddef>
#include <deque>

#include "mediaflow/core/error.hpp"
#include "mediaflow/hal/video_encoder.hpp"

namespace mediaflow::hal {

class MockVideoEncoder final : public IVideoEncoder {
 public:
  explicit MockVideoEncoder(std::chrono::nanoseconds fixed_latency = std::chrono::milliseconds(3));

  // ─── IVideoEncoder ───
  VideoEncoderCapabilities query_capabilities() const noexcept override;
  core::Status configure(const VideoEncoderConfig& config) override;
  core::Status submit_frame(const core::FrameRef& frame, std::chrono::nanoseconds pts) override;
  core::Task<core::Expected<EncodedPacket>> retrieve_packet() override;
  core::Status flush() override;
  std::chrono::nanoseconds latency() const noexcept override;
  VideoStreamParams stream_params() const override;

  // ─── mock 诊断 / 测试驱动 ───
  std::size_t submitted_count() const noexcept { return submitted_count_; }
  std::size_t packet_count() const noexcept { return packet_count_; }
  std::size_t pending_packets() const noexcept { return pending_.size(); }

 private:
  std::chrono::nanoseconds fixed_latency_;
  bool configured_ = false;
  VideoEncoderConfig config_;
  std::deque<EncodedPacket> pending_;
  std::size_t submitted_count_ = 0;
  std::size_t packet_count_ = 0;
};

}  // namespace mediaflow::hal
