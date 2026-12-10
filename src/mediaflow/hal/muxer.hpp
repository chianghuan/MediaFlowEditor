// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#pragma once

// 容器封装抽象接口（design: 编码与封装接口）。
//
// 约束：
// 1. 封装只做写出，不编码、不选择编码格式：流参数由编码阶段显式提供。
// 2. 有序提交是结构性的：同一流内 pts 必须严格递增，否则拒绝；跨流不要求全局有序。
// 3. 交错策略是显式选项，在 open 时固定，同一文件内不得切换。
// 4. 生命周期固定：open → write_header → submit_packet×N → write_trailer → close；
//    文件头/尾各写一次，trailer 写出后数据落盘，close 前即可被外部读取。
// 5. 本头文件不含任何平台 SDK 头文件。

#include <chrono>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "mediaflow/core/error.hpp"
#include "mediaflow/hal/encoded_packet.hpp"
#include "mediaflow/hal/video_encoder.hpp"

namespace mediaflow::hal {

// 封装器支持的音频编码。aac 由编码阶段产出；mp3 只做直通（不经本库编码）。
enum class AudioCodec : std::uint8_t {
  aac = 0,
  mp3 = 1,
};

// 音频流参数：由编码阶段或读取器产出，封装阶段只透传。
// extradata 对 AAC 为 AudioSpecificConfig，MP3 为空；open 返回前由封装器复制。
struct AudioStreamParams {
  AudioCodec codec = AudioCodec::aac;
  std::uint32_t sample_rate = 0;
  std::uint32_t channel_count = 0;
  std::span<const std::uint8_t> extradata;    // AAC: AudioSpecificConfig；MP3: 空
  std::chrono::nanoseconds frame_duration{0};  // 每帧样本数换算的时长
};

// 一路流的参数。按 open 时提供的顺序，其下标即 EncodedPacket::stream_index。
struct StreamParams {
  StreamKind kind = StreamKind::video;
  VideoStreamParams video;  // kind == video 时有效
  AudioStreamParams audio;  // kind == audio 时有效
};

struct MuxOptions {
  // true：由封装器按解码时间缓冲并排出交错顺序（MP4/MOV 默认）。
  // false：按调用方提交顺序原样写出，顺序合法性由调用方负责（分片/流式）。
  bool interleave = true;
  // true：对 MP4/MOV 启用 +faststart，在 write_trailer 时将 moov 索引移至文件头支持流式秒开。
  bool fast_start = false;
  // 可选容器级元数据（如 title / comment / creation_time）。
  std::vector<std::pair<std::string, std::string>> metadata;
};

// 容器封装接口（平台无关；容器库后端实现）。
//
// 错误约定：
//   - 未 open 或未写头就提交包 → 容器写入失败错误，且不产生部分输出
//   - 同一流 pts 非严格递增 → 乱序错误（mux_pts_not_monotonic）
//   - 参数非法（宽高/采样率/声道为 0、stream_index 越界）→ invalid_argument
//   - 视频包声明为长度前缀但字节不是合法的长度前缀序列 → invalid_argument
//   - 底层库失败 → 容器写入失败错误
class IMuxer {
 public:
  IMuxer() = default;
  IMuxer(const IMuxer&) = delete;
  IMuxer& operator=(const IMuxer&) = delete;
  virtual ~IMuxer() = default;

  // 打开输出并配置全部流；streams 为空或参数非法返回 invalid_argument。
  // 允许只含视频流（仅视频导出），此时不传音频参数。
  virtual core::Status open(const std::string& path, std::string_view format,
                            std::span<const StreamParams> streams,
                            const MuxOptions& options = {}) = 0;

  // 写文件头；只能调用一次，未 open 返回 not_ready。
  virtual core::Status write_header() = 0;

  // 提交一个压缩包；按 packet.stream_index 做每流严格递增校验。
  virtual core::Status submit_packet(const EncodedPacket& packet) = 0;

  // 写文件尾并落盘；未写头返回 not_ready，重复调用返回 invalid_argument。
  virtual core::Status write_trailer() = 0;

  // 幂等：停止并释放，可再次 open。
  virtual void close() noexcept = 0;
};

}  // namespace mediaflow::hal
