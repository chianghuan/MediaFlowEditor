// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#include "mediaflow/hal/video_decoder.hpp"

#include <deque>
#include <mutex>

#include "mediaflow/core/error.hpp"
#include "mediaflow/core/runtime/buffer_pool.hpp"

namespace mediaflow::hal {

namespace {

// mock 解码器用 RGBA8 CPU 缓冲作为"占位帧"，payload 内部用简单的 BufferTraits 创建。
// 这里直接从 byte_buffer_traits 派生出一个固定 (w*h*4) 的池，真实纹理后端会换成对应 traits。
core::BufferTraits rgba_buffer_traits(std::uint32_t width, std::uint32_t height) {
  return core::byte_buffer_traits(static_cast<std::size_t>(width) * static_cast<std::size_t>(height) * 4);
}

}  // namespace

class MockVideoDecoder final : public IVideoDecoder {
 public:
  explicit MockVideoDecoder(std::chrono::nanoseconds fixed_latency = std::chrono::milliseconds(2))
      : fixed_latency_(fixed_latency) {}

  // ─── IVideoDecoder ───

  DecoderCapabilities query_capabilities() const noexcept override { return kDefaultCapabilities; }

  core::Status configure(const DecoderConfig& config) override {
    std::lock_guard<std::mutex> lock(mutex_);
    if (config.width == 0 || config.height == 0) {
      return core::ErrorCode::invalid_argument;
    }
    if (!pool_ || pool_traits_.payload_size != config.width * config.height * 4) {
      pool_ = std::make_unique<core::FrameBufferPool>(rgba_buffer_traits(config.width, config.height));
    }
    config_ = config;
    configured_ = true;
    return {};
  }

  core::Status submit_packet(const EncodedPacket& packet) override {
    if (!configured_) return core::ErrorCode::not_ready;
    if (packet.data.empty()) return core::ErrorCode::invalid_argument;

    std::lock_guard<std::mutex> lock(mutex_);
    packets_.push_back(packet);
    return {};
  }

  core::Task<core::Expected<DecodedFrame>> retrieve(const core::VideoToken& token) override {
    // sync_wait 驱动：mock 不挂起，直接产出结果。
    std::unique_lock<std::mutex> lock(mutex_);
    if (!configured_) {
      co_return core::Expected<DecodedFrame>(core::ErrorCode::not_ready);
    }
    if (packets_.empty()) {
      co_return core::Expected<DecodedFrame>(core::ErrorCode::invalid_argument);
    }

    const EncodedPacket packet = packets_.front();
    const ColorInfo output_color = config_.output_color;
    packets_.pop_front();
    lock.unlock();

    // 用帧池产出占位帧。真实后端会在这里对接硬件解码器。
    core::BufferHandle handle = pool_->acquire();
    core::FrameRef frame(std::move(handle));

    // 简单填充一个可识别的 mock payload（全 0x80 作为中间灰）。
    if (void* data = frame.handle().data(); data != nullptr) {
      std::fill_n(static_cast<std::uint8_t*>(data), frame.size(), 0x80);
    }

    DecodedFrame decoded;
    decoded.frame = std::move(frame);
    decoded.pts = packet.pts;
    decoded.decode_latency = fixed_latency_;
    decoded.completion_fence = 0;  // 立即完成
    // 输出表面的色彩描述取自 configure 的请求；下游不得按码流猜测。
    decoded.color = output_color;

    co_return decoded;
  }

  core::Status flush() override {
    std::lock_guard<std::mutex> lock(mutex_);
    packets_.clear();
    return {};
  }

  std::chrono::nanoseconds latency() const noexcept override { return fixed_latency_; }

  // ─── mock 诊断 ───

  std::size_t pending_packets() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return packets_.size();
  }

  std::size_t pool_retained() const { return pool_ ? pool_->retained_count() : 0; }

 private:
  static constexpr DecoderCapabilities kDefaultCapabilities{
      .codec = "h264",
      .max_width = 1920,
      .max_height = 1080,
      .max_session_count = 4,
      .supports_adaptive_resolution = true,
  };

  mutable std::mutex mutex_;
  bool configured_ = false;
  DecoderConfig config_;
  core::BufferTraits pool_traits_;
  std::unique_ptr<core::FrameBufferPool> pool_;
  std::deque<EncodedPacket> packets_;
  std::chrono::nanoseconds fixed_latency_;
};

// 工厂函数：给测试与平台后端链接点。
std::unique_ptr<IVideoDecoder> mediaflow_hal_create_mock_video_decoder(
    std::chrono::nanoseconds fixed_latency) {
  return std::make_unique<MockVideoDecoder>(fixed_latency);
}

}  // namespace mediaflow::hal