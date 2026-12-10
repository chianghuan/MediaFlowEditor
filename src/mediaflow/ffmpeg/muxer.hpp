// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#pragma once

// FFmpeg 容器封装后端（design D5）。
//
// 约束：
// 1. 只封装不编码：流级参数由编码阶段提供，本类不调用 avcodec_open2。
// 2. 本头不包含任何 libav 类型；libav 只在 .cpp 内出现。
// 3. 生命周期固定：open → write_header → submit_packet×N → write_trailer → close。
// 4. 同一流内 pts 必须严格递增；跨流不要求全局有序。
// 5. 交错策略在 open 时固定，同一文件内不切换。
// 6. 视频包按 bitstream_format 统一成起始码后再交给容器库，且与 extradata 布局一致；
//    声明为长度前缀但字节不可解析的包直接拒绝，不写坏文件。

#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <string_view>

#include "mediaflow/core/error.hpp"
#include "mediaflow/core/trace/trace.hpp"
#include "mediaflow/hal/muxer.hpp"

namespace mediaflow::ffmpeg {

class MuxStage final : public hal::IMuxer {
 public:
  explicit MuxStage(core::TokenTracer tracer = {});
  ~MuxStage() override;

  MuxStage(const MuxStage&) = delete;
  MuxStage& operator=(const MuxStage&) = delete;

  core::Status open(const std::string& path, std::string_view format,
                    std::span<const hal::StreamParams> streams,
                    const hal::MuxOptions& options = {}) override;
  core::Status write_header() override;
  core::Status submit_packet(const EncodedPacket& packet) override;
  core::Status write_trailer() override;
  void close() noexcept override;

  // 诊断用只读状态。
  bool opened() const noexcept;
  bool header_written() const noexcept;
  bool trailer_written() const noexcept;

 private:
  class Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace mediaflow::ffmpeg
