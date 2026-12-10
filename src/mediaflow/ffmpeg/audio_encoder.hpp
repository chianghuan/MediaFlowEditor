// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#pragma once

// FFmpeg AAC-LC 音频编码后端。
//
// 输入固定为交错 float32；libav 类型与头文件只出现在实现文件。
// 输出包由 AVPacket 引用计数持有，调用方复制 EncodedPacket 不复制压缩字节。

#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>

#include "mediaflow/core/error.hpp"
#include "mediaflow/core/runtime/request.hpp"
#include "mediaflow/core/trace/trace.hpp"
#include "mediaflow/ffmpeg/encoded_packet.hpp"
#include "mediaflow/ffmpeg/sample_converter.hpp"
#include "mediaflow/hal/muxer.hpp"

namespace mediaflow::ffmpeg {

struct AudioEncoderConfig {
  std::uint32_t sample_rate = 48000;
  std::uint32_t channel_count = 2;
  std::uint32_t bitrate = 192000;
  SampleFormat input_format = SampleFormat::f32_interleaved;
};

struct AudioEncoderOptions {
  core::TokenTracer tracer;
};

class AudioEncoder {
 public:
  explicit AudioEncoder(AudioEncoderOptions options = {});
  ~AudioEncoder();

  AudioEncoder(const AudioEncoder&) = delete;
  AudioEncoder& operator=(const AudioEncoder&) = delete;

  // 重复 configure 会丢弃上一段编码状态；输入只接受交错 float32。
  core::Status configure(const AudioEncoderConfig& config, const core::TokenContext& context = {});

  // 返回的 extradata 视图由编码器持有，configure/reset/close 前保持有效。
  core::Expected<hal::AudioStreamParams> stream_params() const;

  // frames 是每声道样本数；samples 至少包含 frames * channel_count 个交错样本。
  // 时间戳由内部已提交样本数推导，调用方不能指定 pts。
  core::Status submit(std::span<const float> samples, std::size_t frames,
                      const core::TokenContext& context = {});

  // 暂无可输出包返回 not_ready；flush 后全部取完返回 container_eof。
  core::Expected<EncodedPacket> next_packet(const core::TokenContext& context = {});

  // 冲完编码器尾帧；flush 后不再接受新样本。
  core::Status flush(const core::TokenContext& context = {});

  // 保留配置并重建编码会话，清空未取包与样本计数。
  core::Status reset(const core::TokenContext& context = {}) noexcept;

  void close() noexcept;

#if defined(MEDIAFLOW_AUDIO_ENCODER_TESTING)
  // 仅单元测试：破坏已打开上下文的声道布局，驱动真实 FFmpeg 提交失败。
  void corrupt_context_for_test() noexcept;
#endif

 private:
  class Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace mediaflow::ffmpeg
