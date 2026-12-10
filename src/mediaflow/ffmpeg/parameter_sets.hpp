// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#pragma once

// 视频参数集提取：把容器 extradata 或带内关键帧里的 SPS / PPS / VPS 拆成有序列表。
//
// 用途：
// 1. `StreamInfo::video.parameter_sets` 供 `DecoderConfig.parameter_sets` 使用；
// 2. 标记压缩包的 `contains_parameter_sets` / `parameter_sets_offset`。
//
// 顺序约定：H.264 为 SPS, PPS；H.265 为 VPS, SPS, PPS。
// 本头不包含任何 libav 头；本类拥有字节存储并对外暴露稳定视图。

#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

#include "mediaflow/core/error.hpp"

namespace mediaflow::ffmpeg {

enum class VideoCodec : std::uint8_t {
  h264 = 0,
  hevc,
};

enum class ParameterSetSource : std::uint8_t {
  none = 0,
  extradata,
  in_band,
};

class ParameterSetStore {
 public:
  // 解析容器 extradata：H.264 为 AVCC（avcC），H.265 为 HVCC（hvcC）；
  // 若 extradata 本身以起始码开头，则按 AnnexB 扫描。格式非法返回错误且清空。
  core::Status parse_extradata(std::span<const std::uint8_t> extradata, VideoCodec codec);

  // 扫描一个 AnnexB 包，提取参数集并记录首个参数集在包内的起始偏移。
  struct InBandScan {
    bool found = false;
    std::uint32_t offset = 0;
  };
  InBandScan scan_annexb(std::span<const std::uint8_t> packet, VideoCodec codec);

  bool empty() const noexcept { return views_.empty(); }
  ParameterSetSource source() const noexcept { return source_; }
  const std::vector<std::span<const std::uint8_t>>& sets() const noexcept { return views_; }

  void clear() noexcept;

 private:
  void commit(VideoCodec codec,
              std::span<const std::uint8_t> vps,
              std::span<const std::uint8_t> sps,
              std::span<const std::uint8_t> pps,
              ParameterSetSource source,
              bool set_vps);

  std::vector<std::vector<std::uint8_t>> storage_;
  std::vector<std::span<const std::uint8_t>> views_;
  ParameterSetSource source_ = ParameterSetSource::none;
};

}  // namespace mediaflow::ffmpeg
