// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#pragma once

// 视频解码抽象接口（design: 解码接口定型 · D14 fence · D17 BufferTraits）。
//
// 约束（全部来自 design）：
// 1. 解码接口为协程 Task<FrameRef>；取帧是异步的，提交包可以是同步或异步。
// 2. 解码器不得内部丢帧或 latest-wins：token 进、帧出由接口语义保证，丢帧只允许发生在 pump 层。
// 3. 解码器必须上报延迟（latency()），同步模块在呈现时刻对齐计算需要它。
// 4. 异步产物携带 fence（D14），消费方在采样前等待；fence 与纹理在同一元数据结构体内流转。
// 5. 实例跨帧复用（图拓扑持久的前提），不得要求逐帧重建。
// 6. 核心层只持类型擦除指针，不包含任何平台 SDK 头文件；平台差异经能力查询暴露。

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "mediaflow/core/backend/backend_registry.hpp"
#include "mediaflow/core/coroutine/task.hpp"
#include "mediaflow/core/error.hpp"
#include "mediaflow/core/runtime/frame_ref.hpp"
#include "mediaflow/core/runtime/video_token.hpp"
#include "mediaflow/hal/encoded_packet.hpp"
#include "mediaflow/hal/media_info.hpp"
#include "mediaflow/hal/renderer.hpp"

namespace mediaflow::hal {

// 解码能力描述（图编译期经 BackendRegistry::available() 查询）。
struct DecoderCapabilities {
  std::string_view codec;                     // "h264" / "hevc" / "av1"
  std::uint32_t max_width = 0;
  std::uint32_t max_height = 0;
  std::uint32_t max_session_count = 0;       // 并发解码会话上限
  bool supports_adaptive_resolution = false;  // 是否支持运行时分辨率变更
};

// 解码会话配置（图编译成功后一次性提交给后端）。
//
// 关于 parameter_sets：
//   H.264：[SPS, PPS]；H.265：[VPS, SPS, PPS]；AV1：[OBUs with operating point]。
//   MediaCodec 强制要求 configure 时就提供（否则 configure 直接失败）。
//   VideoToolbox / AVCodec 可留空，后端会从第一个 contains_parameter_sets=true
//   的 key frame submit 时延迟提取并初始化。
//
//   configure 是同步调用，后端会在返回前把 parameter_sets 里的 span 内容拷贝到
//   自己的内部 buffer，调用方可立即释放原始数据。
struct DecoderConfig {
  DecoderCapabilities selected_capabilities;
  std::uint32_t width = 0;
  std::uint32_t height = 0;
  std::uint32_t fps_numerator = 30;
  std::uint32_t fps_denominator = 1;

  // 可选：码流参数集列表。顺序由 codec 约定。
  // 调用方持有数据；configure 返回后可安全释放。
  std::vector<std::span<const std::uint8_t>> parameter_sets;

  // 可选：期望的输出色彩描述。unspecified 表示由码流/后端决定。
  // 显式设置时后端必须按该描述输出，不支持则返回 unsupported_format。
  ColorInfo output_color;
  // 渲染器支持零拷贝平台缓冲导入（如 CVPixelBuffer → CVMetalTextureCache）时置位，
  // 平台硬解可直接输出 TextureKind::platform_buffer 省去整帧 CPU memcpy。
  bool prefer_platform_buffer = false;
};

// 解码产出的紧凑平面 YUV 格式标识（自描述，供装配层按真实解码输出建色转链，
// 不依赖具体解码器子类）。
enum class DecodedPixelFormat : std::uint8_t {
  unknown = 0,
  yuv420p,
  yuv422p,
  yuv444p,
  nv12,
  yuv420p10le,
};

// 解码输出：FrameRef + fence 完成信号 + 实际解码延迟。
struct DecodedFrame {
  core::FrameRef frame;                                       // 只读帧视图
  std::chrono::nanoseconds pts{0};                            // 帧呈现时间戳
  std::chrono::nanoseconds decode_latency{0};                 // 解码耗时（从提交到帧就绪）
  // fence 由平台后端实现：mock 后端设为立即完成。
  // 核心层不感知具体类型，由消费方在采样前等待。
  std::uint64_t completion_fence = 0;                         // 0 = 立即完成
  // 输出表面的色彩描述；逐跳传递，下游不得猜测。
  ColorInfo color;
  // 解码产出的有效像素尺寸与平面布局；0 / unknown 表示由上下文推断（兼容旧 mock/测试）。
  std::uint32_t width = 0;
  std::uint32_t height = 0;
  DecodedPixelFormat pixel_format = DecodedPixelFormat::unknown;
  TextureKind texture_kind = TextureKind::cpu_buffer;
};

// 视频解码接口（平台后端必须实现）。
//
// 实现要求（design 解码接口定型）：
// - submit_packet(packet)：提交压缩包。返回排队结果；不得阻塞执行器。
// - retrieve(token)：协程，产出 DecodedFrame 或错误。
// - flush()：重置内部状态，等待所有在途包被消费或丢弃。
// - query_capabilities()：返回本后端的能力描述。
// - latency()：当前解码延迟估计（用于同步对齐）。
//
// 生命周期：
//   1. 构造 → query_capabilities() → configure(config)
//   2. 循环：submit_packet() × N，然后 retrieve() 取帧
//   3. flush() 在 seek / 代次切换时调用
//   4. 析构：后端清理
class IVideoDecoder {
 public:
  IVideoDecoder() = default;
  IVideoDecoder(const IVideoDecoder&) = delete;
  IVideoDecoder& operator=(const IVideoDecoder&) = delete;
  virtual ~IVideoDecoder() = default;

  // 能力查询（图编译期调用，不是 token 热路径）。
  virtual DecoderCapabilities query_capabilities() const noexcept = 0;

  // 配置会话；在 submit_packet 之前调用。重复调用可重置（允许分辨率变更）。
  virtual core::Status configure(const DecoderConfig& config) = 0;

  // 提交一个压缩包。后端不接管数据所有权（调用方持有并在 retrieve 完成前不释放）。
  virtual core::Status submit_packet(const EncodedPacket& packet) = 0;

  // 异步取帧：产出 DecodedFrame 或错误。
  // token 携带 epoch 与 CancelView，后端应在每包/每帧边界检查 token.cancelled()，
  // 代次失效时提前返回取消，缩短 seek 后旧解码的收尾延迟。
  virtual core::Task<core::Expected<DecodedFrame>> retrieve(const core::VideoToken& token) = 0;

  // 通知解码器输入流已达 EOF，进入排空模式（如 FFmpeg avcodec_send_packet(nullptr)、
  // MediaCodec BUFFER_FLAG_END_OF_STREAM），使后续 retrieve() 刷出内部 DPB 缓冲的尾帧，
  // 直至返回 not_ready 或 container_eof；下一次 flush() 退出排空模式。
  virtual core::Status signal_end_of_stream() { return {}; }

  // 重置内部状态，丢弃所有在途包；等待所有尚未完成的 retrieve 结束或被取消。
  virtual core::Status flush() = 0;

  // 当前解码延迟估计；同步模块在播放期周期性读取。
  virtual std::chrono::nanoseconds latency() const noexcept = 0;
};

// 将任意 IVideoDecoder 包装为 core::Backend，供平台后端注册到 BackendRegistry，
// 上层装配通过能力工厂获取解码器所有权而无需依赖具体平台头文件。
class VideoDecoderBackend final : public core::Backend {
 public:
  VideoDecoderBackend(std::string name, std::unique_ptr<IVideoDecoder> decoder)
      : name_(std::move(name)), decoder_(std::move(decoder)) {}

  core::BackendKind kind() const noexcept override { return core::BackendKind::decoder; }
  std::string_view name() const noexcept override { return name_; }

  IVideoDecoder* decoder() noexcept { return decoder_.get(); }
  const IVideoDecoder* decoder() const noexcept { return decoder_.get(); }
  std::unique_ptr<IVideoDecoder> take_decoder() noexcept { return std::move(decoder_); }

 private:
  std::string name_;
  std::unique_ptr<IVideoDecoder> decoder_;
};

}  // namespace mediaflow::hal
