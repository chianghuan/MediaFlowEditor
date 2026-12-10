// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#pragma once

// Apple VideoToolbox 硬件视频解码器（macOS / iOS 共享）。
//
// 约束：
// 1. 实现 hal::IVideoDecoder，本头不包含任何 Apple SDK 头文件。
// 2. 支持 H.264 与 HEVC（AVCC/HVCC 长度前缀直通 + AnnexB 自动转换）。
// 3. 输出紧凑 NV12（420BiPlanar），并在 DecodedFrame 中自描述 width / height / pixel_format。
// 4. 内部使用异步硬件流水线 + 按呈现顺序（PTS）精确重排，满足 FrameReorderBuffer 呈现顺序契约。

#include <chrono>
#include <cstdint>
#include <memory>

#include "mediaflow/core/coroutine/task.hpp"
#include "mediaflow/core/error.hpp"
#include "mediaflow/core/runtime/video_token.hpp"
#include "mediaflow/core/trace/trace.hpp"
#include "mediaflow/hal/video_decoder.hpp"

namespace mediaflow::platform::apple {

struct VideoToolboxOptions {
  core::TokenTracer tracer;
  // true：configure 缺少参数集直接失败；false：允许首关键帧带内参数集延迟初始化。
  bool strict_parameter_sets = false;
  // true：macOS 上强制仅使用硬件解码器（无硬解时 configure 失败，便于回落软解）；
  // false：优先硬件解码器，允许 VideoToolbox 内部回落。
  bool require_hardware = false;
};

class VideoToolboxVideoDecoder final : public hal::IVideoDecoder {
 public:
  explicit VideoToolboxVideoDecoder(VideoToolboxOptions options = {});
  ~VideoToolboxVideoDecoder() override;

  VideoToolboxVideoDecoder(const VideoToolboxVideoDecoder&) = delete;
  VideoToolboxVideoDecoder& operator=(const VideoToolboxVideoDecoder&) = delete;

  hal::DecoderCapabilities query_capabilities() const noexcept override;
  core::Status configure(const hal::DecoderConfig& config) override;
  core::Status submit_packet(const hal::EncodedPacket& packet) override;
  core::Task<core::Expected<hal::DecodedFrame>> retrieve(const core::VideoToken& token) override;
  core::Status signal_end_of_stream() override;
  core::Status flush() override;
  std::chrono::nanoseconds latency() const noexcept override;

  // 当前会话是否运行在真正的硬件加速器上（仅在会话建立后有效，用于诊断与单测）。
  bool using_hardware_decoder() const noexcept;

 private:
  class Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace mediaflow::platform::apple
