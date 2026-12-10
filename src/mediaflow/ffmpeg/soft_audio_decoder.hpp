// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#pragma once

// FFmpeg 软音频解码后端（音频侧；实现位于 ffmpeg/ 子树，供音频阶段调用）。
//
// 约束：
// 1. 本头不包含任何 libav 头，libav 只在 .cpp 内出现。
// 2. 输出固定为平面 float32；解码器给出其他样本格式时返回 unsupported_format，
//    采样率/样本格式转换由 SampleConverter 承担，解码器不做隐式转换。
// 3. 同步驱动：submit_packet 只入队，retrieve 在调用方执行器上同步 send/receive；
//    暂无可输出块时返回 not_ready，不挂起、不丢包。
// 4. MP3 不需要附属数据；AAC 的 AudioSpecificConfig 由 configure 原样注入。
// 5. 实例跨帧复用：flush 只重置解码器状态与队列，不重建上下文。

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <vector>

#include "mediaflow/core/coroutine/task.hpp"
#include "mediaflow/core/error.hpp"
#include "mediaflow/core/runtime/frame_ref.hpp"
#include "mediaflow/core/runtime/request.hpp"
#include "mediaflow/core/trace/trace.hpp"
#include "mediaflow/ffmpeg/encoded_packet.hpp"

namespace mediaflow::ffmpeg {

struct SoftAudioDecoderOptions {
  // 可选的 token 级追踪；未绑定 Logger 时为空操作。
  core::TokenTracer tracer;
};

struct SoftAudioDecoderConfig {
  std::string codec;  // "mp3" / "aac"
  // AAC 的 AudioSpecificConfig；MP3 为空。configure 返回前复制，调用方随后可释放。
  std::vector<std::span<const std::uint8_t>> parameter_sets;
};

// 解码产出的一块音频：平面 float32，第 c 声道从第 c * frame_count 个样本开始。
// samples.size() 是缓冲容量上界（不小于 channel_count * frame_count * 4），
// 读取时以 frame_count 为准。
struct PcmBlock {
  core::FrameRef samples;
  std::uint32_t sample_rate = 0;
  std::uint32_t channel_count = 0;
  std::size_t frame_count = 0;
  std::chrono::nanoseconds pts{0};
};

class FFmpegSoftAudioDecoder {
 public:
  explicit FFmpegSoftAudioDecoder(SoftAudioDecoderOptions options = {});
  ~FFmpegSoftAudioDecoder();

  FFmpegSoftAudioDecoder(const FFmpegSoftAudioDecoder&) = delete;
  FFmpegSoftAudioDecoder& operator=(const FFmpegSoftAudioDecoder&) = delete;

  // 未知/缺失编码名返回 unsupported_format，编码名为空返回 invalid_argument。
  core::Status configure(const SoftAudioDecoderConfig& config);

  // 未 configure 返回 not_ready；空包或非音频包返回 invalid_argument。
  core::Status submit_packet(const EncodedPacket& packet);

  // 取一块解码结果；没有可输出数据返回 not_ready，流结束返回 container_eof。
  core::Task<core::Expected<PcmBlock>> retrieve(const core::TokenContext& context);

  // 清空解码器内部状态与待解码队列；配置保持不变。
  core::Status flush();

 private:
  class Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace mediaflow::ffmpeg
