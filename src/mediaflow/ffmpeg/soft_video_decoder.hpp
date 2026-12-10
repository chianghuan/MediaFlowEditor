// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#pragma once

// FFmpeg 软解码后端（design D10）。
//
// 约束：
// 1. 实现 hal::IVideoDecoder；不注册进 BackendRegistry（注册归 video-decode-pipeline）。
// 2. 本头不包含任何 libav 头，libav 只在 .cpp 内出现。
// 3. 输出保持源平面格式（8bit → yuv420p，10bit → yuv420p10le），不缩放、不调用 swscale。
// 4. 同步驱动：submit_packet 只做格式适配与入队，retrieve 在调用方执行器上同步
//    send/receive；暂无可输出帧时返回 not_ready，不挂起、不丢帧。
// 5. 比特流适配：声明为 avcc 的包在入队时转成起始码；长度前缀不可解析返回 invalid_argument。
//    声明为 annexb 的包原样提交。判断依据是包上的声明，不按容器名推断。
// 6. 参数集：configure 的 parameter_sets 拼成 AnnexB extradata；为空时依赖带内参数集。
//    关键帧既无带外也无带内参数集时返回 missing_parameter_sets，不静默输出空帧。
// 7. 实例跨帧复用：flush 只重置解码器状态与队列，不重建上下文。

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <vector>

#include "mediaflow/core/coroutine/task.hpp"
#include "mediaflow/core/error.hpp"
#include "mediaflow/core/runtime/frame_ref.hpp"
#include "mediaflow/core/runtime/video_token.hpp"
#include "mediaflow/core/trace/trace.hpp"
#include "mediaflow/hal/video_decoder.hpp"

namespace mediaflow::ffmpeg {

// 实际输出的平面 YUV 像素格式（不包含缩放/色彩转换后的格式）。
enum class YuvFormat : std::uint8_t {
  yuv420p = 0,
  yuv420p10le,
  yuv422p,
  yuv444p,
  nv12,
};

// 实际输出布局；测试按此把帧写成裸 YUV，下游色彩转换也据此读平面。
struct YuvLayout {
  std::uint32_t width = 0;
  std::uint32_t height = 0;
  YuvFormat format = YuvFormat::yuv420p;
  std::uint32_t bytes_per_sample = 1;
  std::vector<std::size_t> plane_sizes;  // 紧凑排布，按 Y,U,V（NV12 为 Y,UV）

  std::size_t total_bytes() const noexcept {
    std::size_t total = 0;
    for (const std::size_t size : plane_sizes) {
      total += size;
    }
    return total;
  }

  friend bool operator==(const YuvLayout&, const YuvLayout&) noexcept = default;
};

// 按像素格式与尺寸计算紧凑布局（无行对齐填充）。
YuvLayout make_yuv_layout(YuvFormat format, std::uint32_t width, std::uint32_t height);

struct SoftDecoderOptions {
  // 可选的 token 级追踪；未绑定 Logger 时为空操作。
  core::TokenTracer tracer;
  // true：configure 缺少参数集直接失败，对齐硬解后端「配置期必须提供 SPS/PPS」的语义。
  // false：允许依赖关键帧内携带的参数集（软解默认）。
  bool strict_parameter_sets = false;
  // FFmpeg 软解线程数：0 表示自动按 CPU 核心数选择（开启帧级+切片级并行）；1 表示单线程。
  std::uint32_t thread_count = 0;
};

class FFmpegSoftVideoDecoder final : public hal::IVideoDecoder {
 public:
  explicit FFmpegSoftVideoDecoder(SoftDecoderOptions options = {});
  ~FFmpegSoftVideoDecoder() override;

  FFmpegSoftVideoDecoder(const FFmpegSoftVideoDecoder&) = delete;
  FFmpegSoftVideoDecoder& operator=(const FFmpegSoftVideoDecoder&) = delete;

  hal::DecoderCapabilities query_capabilities() const noexcept override;
  core::Status configure(const hal::DecoderConfig& config) override;
  core::Status submit_packet(const EncodedPacket& packet) override;
  core::Task<core::Expected<hal::DecodedFrame>> retrieve(const core::VideoToken& token) override;
  core::Status signal_end_of_stream() override;
  core::Status flush() override;
  std::chrono::nanoseconds latency() const noexcept override;

  // 最近一帧的输出布局；尚未解出任何帧时为空。
  std::optional<YuvLayout> layout() const;

  // 把本解码器产出的一帧按布局紧凑拷贝到调用方缓冲（无行对齐填充）。
  // out 的长度必须等于 layout()->total_bytes()，否则返回 invalid_argument。
  core::Status copy_yuv(const core::FrameRef& frame, std::span<std::uint8_t> out) const;

 private:
  class Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace mediaflow::ffmpeg
