// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#pragma once

// FFmpeg 软件视频编码后端（支持 H.264 / HEVC）。
//
// 约束：
// 1. 本头不包含任何 libav 头文件；libav 类型只出现在 .cpp 实现文件内。
// 2. 不依赖 libswscale（LGPL/无 GPL 约束）：内部自带 BT.709/BT.601 BGRA8/RGBA8 -> YUV420P 转换。
// 3. submit_frame 接受 hal::GpuTexture（TextureKind::cpu_buffer，bgra8 或 rgba8）。
// 4. retrieve_packet 暂无可输出包返回 ErrorCode::not_ready；flush 排空后返回 ErrorCode::container_eof。

#include <chrono>
#include <memory>
#include <string>

#include "mediaflow/hal/video_encoder.hpp"

namespace mediaflow::ffmpeg {

class FFmpegSoftVideoEncoder final : public hal::IVideoEncoder {
 public:
  FFmpegSoftVideoEncoder();
  ~FFmpegSoftVideoEncoder() override;

  FFmpegSoftVideoEncoder(const FFmpegSoftVideoEncoder&) = delete;
  FFmpegSoftVideoEncoder& operator=(const FFmpegSoftVideoEncoder&) = delete;

  hal::VideoEncoderCapabilities query_capabilities() const noexcept override;
  core::Status configure(const hal::VideoEncoderConfig& config) override;
  core::Status submit_frame(const core::FrameRef& frame,
                            std::chrono::nanoseconds pts) override;
  core::Task<core::Expected<hal::EncodedPacket>> retrieve_packet() override;
  core::Status flush() override;
  std::chrono::nanoseconds latency() const noexcept override;
  hal::VideoStreamParams stream_params() const override;

  // 当前已配置底层编码器名称（如 "ffmpeg-libx264" / "ffmpeg-libx265"），供诊断与快照回显。
  std::string backend_name() const;

 private:
  class Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace mediaflow::ffmpeg
