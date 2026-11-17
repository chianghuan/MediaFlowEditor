#pragma once

// VideoDecodeStage：视频解码阶段（design D3 实例复用 / D14 / 解码失败与 flush）。
//
// 契约：
// 1. 解码器实例由构造注入并持久持有，跨 token 复用；configure 只做一次。
// 2. 压缩包按解码顺序从 DemuxStage 取，解码产物经 FrameReorderBuffer
//    按呈现顺序（pts）释放；每个 token 至多产出一帧。
// 3. epoch 变更（seek）与不连续事件都走 decoder.flush() + 重排缓冲清空；
//    失败映射为 StageStatus::failed，不销毁解码器、不中断其它轨道。
// 4. 流结束仍没有目标帧时返回 missing，与处理失败区分。

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string_view>

#include "mediaflow/core/runtime/stage.hpp"
#include "mediaflow/core/runtime/token.hpp"
#include "mediaflow/hal/video_decoder.hpp"
#include "mediaflow/pipeline/demux_stage.hpp"
#include "mediaflow/pipeline/frame_reorder.hpp"

namespace mediaflow::pipeline {

struct VideoDecodeConfig {
  // configure 参数（尺寸 / 帧率 / 参数集 / 输出色彩）。
  hal::DecoderConfig decoder;
  // 单个 token 最多向解码器提交的包数，防止坏流导致无限推进。
  std::size_t max_packets_per_token = 4096;
};

class VideoDecodeStage final : public core::Stage {
 public:
  VideoDecodeStage(std::string_view name, core::Executor& executor,
                   std::unique_ptr<hal::IVideoDecoder> decoder, DemuxStage& demux,
                   VideoDecodeConfig config);
  ~VideoDecodeStage() override = default;

  VideoDecodeStage(const VideoDecodeStage&) = delete;
  VideoDecodeStage& operator=(const VideoDecodeStage&) = delete;

  const VideoDecodeConfig& config() const noexcept { return config_; }
  hal::IVideoDecoder& decoder() noexcept { return *decoder_; }

 protected:
  core::Task<core::StageResult> on_execute(const core::Token& token) override;

 private:
  std::unique_ptr<hal::IVideoDecoder> decoder_;
  DemuxStage& demux_;
  VideoDecodeConfig config_;
  FrameReorderBuffer reorder_;

  bool configured_ = false;
  bool have_epoch_ = false;
  std::uint64_t epoch_ = 0;
  bool demux_exhausted_ = false;
};

}  // namespace mediaflow::pipeline
