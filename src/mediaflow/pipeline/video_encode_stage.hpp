// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#pragma once

// VideoEncodeStage：把合成输出提交给视频编码器并向下游传递压缩包（D-D）。
//
// 所有权：编码器实例由导出装配层持有，本阶段只引用，不接管生命周期。
// 装配顺序：prepare()（配置编码器）→ 读取 stream_params() 装配封装器 →
// open/write_header → 运行导出图。
//
// 取包语义：每个 token 提交一帧并尝试取一个包；编码器尚未就绪时返回 missing
// （不丢帧、不重排，包会在后续 token 上产出），其它错误显式失败。

#include <cstddef>
#include <string_view>

#include "mediaflow/core/runtime/buffer_pool.hpp"
#include "mediaflow/core/runtime/video_stage.hpp"
#include "mediaflow/hal/encoded_packet.hpp"
#include "mediaflow/hal/video_encoder.hpp"

namespace mediaflow::pipeline {

// 下游（MuxerStage）读取的池化载荷；压缩包数据的所有权由 packet.owner 保持。
struct EncodedPacketFrame {
  hal::EncodedPacket packet;
};

struct VideoEncodeConfig {
  hal::VideoEncoderConfig encoder;
};

class VideoEncodeStage final : public core::VideoStage {
 public:
  VideoEncodeStage(std::string_view name, core::Executor& executor, hal::IVideoEncoder& encoder,
                   VideoEncodeConfig config);
  ~VideoEncodeStage() override = default;

  VideoEncodeStage(const VideoEncodeStage&) = delete;
  VideoEncodeStage& operator=(const VideoEncodeStage&) = delete;

  // 配置编码器并缓存流参数；装配层在打开封装器前调用。重复调用允许（参数变更）。
  core::Status prepare();
  bool prepared() const noexcept { return prepared_; }
  const hal::VideoStreamParams& stream_params() const noexcept { return stream_params_; }

  std::size_t submitted() const noexcept { return submitted_; }
  std::size_t emitted() const noexcept { return emitted_; }

 protected:
  core::Task<core::VideoResult> on_execute(const core::VideoToken& token) override;

 private:
  hal::IVideoEncoder& encoder_;
  VideoEncodeConfig config_;
  bool prepared_ = false;
  hal::VideoStreamParams stream_params_;
  core::FrameBufferPool packet_pool_;
  std::size_t submitted_ = 0;
  std::size_t emitted_ = 0;
};

}  // namespace mediaflow::pipeline
