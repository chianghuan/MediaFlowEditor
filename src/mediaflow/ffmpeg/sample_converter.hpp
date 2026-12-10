// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#pragma once

// 采样格式 / 采样率 / 声道布局转换（design D6b）。
//
// 约束：
// 1. 本头不包含任何 libav 类型，libav 只在 .cpp 内出现。
// 2. 输出缓冲由调用方提供，convert 内部不分配（实时回调路径可用）。
// 3. 图内部契约是平面 f32；设备边界与离线输出边界是交错 f32。
// 4. reset 是 seek/flush 的唯一状态清空入口，避免跨定位携带插值历史。

#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>

#include "mediaflow/core/error.hpp"

namespace mediaflow::ffmpeg {

enum class SampleFormat : std::uint8_t {
  f32_planar = 0,
  f32_interleaved = 1,
};

class SampleConverter {
 public:
  SampleConverter();
  ~SampleConverter();

  SampleConverter(const SampleConverter&) = delete;
  SampleConverter& operator=(const SampleConverter&) = delete;

  // 建立转换器；同一实例重复 configure 会丢弃旧的转换历史。
  core::Status configure(SampleFormat in_format, std::uint32_t in_rate, std::uint32_t in_channels,
                         SampleFormat out_format, std::uint32_t out_rate,
                         std::uint32_t out_channels);

  // in 必须是整块样本（平面格式按声道分段、交错格式按帧交织）。
  // out 的长度必须至少为 out_capacity * out_channels。
  // 返回本次写出的帧数；不足一帧的尾样本留在转换器内部，下次继续输出。
  core::Expected<std::size_t> convert(std::span<const float> in, std::size_t in_frames,
                                      std::span<float> out, std::size_t out_capacity);

  // 给定输入帧数时可写出的最大帧数上界（含重采样器延迟余量）。
  std::size_t max_output_frames(std::size_t in_frames) const noexcept;

  core::Status reset() noexcept;

 private:
  class Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace mediaflow::ffmpeg
