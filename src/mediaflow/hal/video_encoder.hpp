// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#pragma once

// 视频编码抽象接口（design: 编码与封装接口 · 能力查询经后端工厂）。
//
// 约束：
// 1. 编码器实例跨帧复用；不要求逐帧重建。
// 2. submit_frame 提交的是渲染完成的帧（FrameRef），不得在该调用内做长耗时同步等待。
// 3. retrieve_packet 是异步取包；编码器不得内部重排或丢弃已接受的帧。
// 4. 编码器 MUST 上报编码延迟（导出窗口用它估算在途帧数）。
// 5. 流参数（codec / 宽高 / 帧时长 / 参数集）经 stream_params() 提供给封装器，
//    封装器不得自行推断编码格式。
// 6. 本头文件不含任何平台 SDK 头文件；能力经 query_capabilities() 上报。

#include <chrono>
#include <cstdint>
#include <span>
#include <vector>

#include "mediaflow/core/coroutine/task.hpp"
#include "mediaflow/core/error.hpp"
#include "mediaflow/core/runtime/frame_ref.hpp"
#include "mediaflow/hal/encoded_packet.hpp"
#include "mediaflow/hal/media_info.hpp"

namespace mediaflow::hal {

enum class VideoCodec : std::uint8_t {
  h264 = 0,
  hevc,
  av1,
};

enum class VideoQualityPreset : std::uint8_t {
  low = 0,
  standard,
  high,
  ultra,
};

enum class VideoRateControlMode : std::uint8_t {
  preset_auto = 0,   // 按 quality_preset + 分辨率/帧率/codec 自动推导（若 bitrate > 0 则按 vbr）
  constant_quality,  // 恒定画质（quality in [0.0, 1.0]，各后端内部映射 CRF/QP/Quality）
  vbr,               // 可变码率（bitrate + max_bitrate VBV 上限）
  cbr,               // 恒定码率
};

enum class EncoderSpeedPreset : std::uint8_t {
  fast = 0,
  balanced,
  quality,
};

enum class VideoProfile : std::uint8_t {
  auto_select = 0,
  h264_baseline,
  h264_main,
  h264_high,
  hevc_main,
  hevc_main10,
};

// 编码能力描述（导出图编译期经后端工厂查询）。
struct VideoEncoderCapabilities {
  VideoCodec codec = VideoCodec::h264;
  std::uint32_t max_width = 0;
  std::uint32_t max_height = 0;
  std::uint32_t max_session_count = 0;  // 并发编码会话上限（预览 + 导出）
  bool supports_hdr = false;            // 是否支持 PQ/HLG 与 10/12bit 输入
};

struct VideoEncoderConfig {
  VideoEncoderCapabilities selected_capabilities;
  VideoCodec codec = VideoCodec::h264;
  std::uint32_t width = 0;
  std::uint32_t height = 0;
  std::uint32_t fps_numerator = 30;
  std::uint32_t fps_denominator = 1;
  std::uint64_t bitrate = 0;  // bit/s；0 表示由后端按质量预设决定
  // 期望输入色彩描述；与后端能力不匹配时 configure 返回 unsupported_format。
  ColorInfo input_color;

  // 码控与画质扩展参数：
  VideoProfile profile = VideoProfile::auto_select;
  EncoderSpeedPreset speed_preset = EncoderSpeedPreset::balanced;
  VideoRateControlMode rate_control = VideoRateControlMode::preset_auto;
  VideoQualityPreset quality_preset = VideoQualityPreset::high;
  float quality = 0.8F;                              // constant_quality 归一化画质 [0.0, 1.0]
  std::uint64_t max_bitrate = 0;                     // vbr 峰值上限；0 表示默认 1.5x bitrate
  std::chrono::milliseconds keyframe_interval{2000}; // 0 表示 All-Intra 全关键帧
  int max_b_frames = -1;                             // < 0 按后端与 profile 默认；0 禁用 B 帧
  bool closed_gop = true;
};

// 视频流参数：编码阶段产出、封装阶段消费的流级元信息。
// parameter_sets 由编码后端在 stream_params() 返回前复制到自有存储，
// 调用方把内容交给封装器后即可释放原始数据。
struct VideoStreamParams {
  VideoCodec codec = VideoCodec::h264;
  std::uint32_t width = 0;
  std::uint32_t height = 0;
  std::chrono::nanoseconds frame_duration{0};  // 1/fps，封装器据此设置流时间基
  std::vector<std::span<const std::uint8_t>> parameter_sets;  // H.264: SPS,PPS；H.265: VPS,SPS,PPS
  ColorInfo color;
};

// 视频编码接口（平台后端必须实现）。
//
// 生命周期：
//   1. 构造 → query_capabilities() → configure(config)
//   2. 循环：submit_frame() × N，retrieve_packet() 取包
//   3. flush() 冲出在途帧（导出窗口结束时调用一次）
//   4. 析构：后端清理
class IVideoEncoder {
 public:
  IVideoEncoder() = default;
  IVideoEncoder(const IVideoEncoder&) = delete;
  IVideoEncoder& operator=(const IVideoEncoder&) = delete;
  virtual ~IVideoEncoder() = default;

  // 能力查询（导出图编译期调用，不是热路径）。
  virtual VideoEncoderCapabilities query_capabilities() const noexcept = 0;

  // 配置会话；宽高/帧率为 0 返回 invalid_argument，能力不支持返回 unsupported_format。
  // 重复调用可重置（允许导出参数变化）。
  virtual core::Status configure(const VideoEncoderConfig& config) = 0;

  // 提交一帧待编码画面；未 configure 返回 not_ready。
  // 后端不接管 frame 所有权（FrameRef 自带引用计数，可安全持有到编码完成）。
  virtual core::Status submit_frame(const core::FrameRef& frame,
                                    std::chrono::nanoseconds pts) = 0;

  // 异步取包：产出一个压缩包或错误。编码器不保证输出 pts 与提交顺序一致，
  // 但不得丢失或合并已接受的帧。
  virtual core::Task<core::Expected<EncodedPacket>> retrieve_packet() = 0;

  // 冲出编码器内部缓存的帧；导出窗口结束前必须调用。
  virtual core::Status flush() = 0;

  // 当前编码延迟估计；导出窗口用它估算在途帧数。
  virtual std::chrono::nanoseconds latency() const noexcept = 0;

  // 流参数；必须在 configure 成功后调用。
  virtual VideoStreamParams stream_params() const = 0;
};

}  // namespace mediaflow::hal
