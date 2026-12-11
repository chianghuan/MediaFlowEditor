// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#include "mediaflow/platform/apple/videotoolbox_decoder.hpp"

#include <CoreFoundation/CoreFoundation.h>
#include <CoreMedia/CoreMedia.h>
#include <CoreVideo/CoreVideo.h>
#include <TargetConditionals.h>
#include <VideoToolbox/VideoToolbox.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <deque>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <span>
#include <string_view>
#include <utility>
#include <vector>

#include "mediaflow/core/runtime/buffer_pool.hpp"
#include "mediaflow/platform/apple/cv_pixel_buffer_box.hpp"

namespace mediaflow::platform::apple {
namespace {

constexpr std::uint32_t kMaxDimension = 8192;
constexpr std::int32_t kNanosecondsTimescale = 1'000'000'000;
constexpr std::size_t kDefaultBFrameReorderDepth = 4;
constexpr std::size_t kMaxReorderDepth = 16;
constexpr std::size_t kFramePoolRetained = 64;

enum class CodecKind : std::uint8_t {
  unknown = 0,
  h264,
  hevc,
};

CodecKind parse_codec(std::string_view name) noexcept {
  if (name == "h264" || name == "avc" || name == "avc1") {
    return CodecKind::h264;
  }
  if (name == "hevc" || name == "h265" || name == "hvc1" || name == "hev1") {
    return CodecKind::hevc;
  }
  return CodecKind::unknown;
}

std::span<const std::uint8_t> strip_start_code(std::span<const std::uint8_t> nalu) noexcept {
  if (nalu.size() >= 4 && nalu[0] == 0 && nalu[1] == 0 && nalu[2] == 0 && nalu[3] == 1) {
    return nalu.subspan(4);
  }
  if (nalu.size() >= 3 && nalu[0] == 0 && nalu[1] == 0 && nalu[2] == 1) {
    return nalu.subspan(3);
  }
  return nalu;
}

bool is_parameter_set_nalu(CodecKind codec, std::span<const std::uint8_t> nalu) noexcept {
  if (nalu.empty()) {
    return false;
  }
  if (codec == CodecKind::h264) {
    const int type = nalu[0] & 0x1F;
    return type == 7 || type == 8;
  }
  if (codec == CodecKind::hevc) {
    const int type = (nalu[0] >> 1) & 0x3F;
    return type == 32 || type == 33 || type == 34;
  }
  return false;
}

// 校验 4 字节大端长度前缀 AVCC/HVCC 负载的完整性。
bool validate_length_prefixed(std::span<const std::uint8_t> input) noexcept {
  if (input.empty()) {
    return false;
  }
  std::size_t pos = 0;
  while (pos < input.size()) {
    if (input.size() - pos < 4) {
      return false;
    }
    const std::size_t len = (static_cast<std::size_t>(input[pos]) << 24) |
                            (static_cast<std::size_t>(input[pos + 1]) << 16) |
                            (static_cast<std::size_t>(input[pos + 2]) << 8) |
                            static_cast<std::size_t>(input[pos + 3]);
    pos += 4;
    if (len == 0 || len > input.size() - pos) {
      return false;
    }
    pos += len;
  }
  return true;
}

std::size_t find_start_code(std::span<const std::uint8_t> data, std::size_t from,
                            std::size_t& code_len) noexcept {
  for (std::size_t i = from; i + 2 < data.size(); ++i) {
    if (data[i] == 0 && data[i + 1] == 0) {
      if (data[i + 2] == 1) {
        code_len = 3;
        return i;
      }
      if (i + 3 < data.size() && data[i + 2] == 0 && data[i + 3] == 1) {
        code_len = 4;
        return i;
      }
    }
  }
  code_len = 0;
  return data.size();
}

// 将 AnnexB 码流拆分为 4 字节大端长度前缀 AVCC/HVCC，同时可选提取带内参数集。
bool annexb_to_avcc(std::span<const std::uint8_t> input, CodecKind codec,
                    std::vector<std::uint8_t>& avcc_out,
                    std::vector<std::vector<std::uint8_t>>* extracted_ps) {
  avcc_out.clear();
  avcc_out.reserve(input.size() + 16);

  std::size_t code_len = 0;
  std::size_t pos = find_start_code(input, 0, code_len);
  if (pos == input.size()) {
    return false;
  }

  while (pos < input.size()) {
    const std::size_t nalu_start = pos + code_len;
    std::size_t next_code_len = 0;
    const std::size_t next_pos = find_start_code(input, nalu_start, next_code_len);
    const std::size_t nalu_size = next_pos - nalu_start;
    if (nalu_size > 0) {
      const std::span<const std::uint8_t> nalu = input.subspan(nalu_start, nalu_size);
      if (is_parameter_set_nalu(codec, nalu)) {
        if (extracted_ps != nullptr) {
          extracted_ps->emplace_back(nalu.begin(), nalu.end());
        }
      } else {
        const auto len32 = static_cast<std::uint32_t>(nalu_size);
        avcc_out.push_back(static_cast<std::uint8_t>((len32 >> 24) & 0xFFU));
        avcc_out.push_back(static_cast<std::uint8_t>((len32 >> 16) & 0xFFU));
        avcc_out.push_back(static_cast<std::uint8_t>((len32 >> 8) & 0xFFU));
        avcc_out.push_back(static_cast<std::uint8_t>(len32 & 0xFFU));
        avcc_out.insert(avcc_out.end(), nalu.begin(), nalu.end());
      }
    }
    pos = next_pos;
    code_len = next_code_len;
  }
  return !avcc_out.empty() || (extracted_ps != nullptr && !extracted_ps->empty());
}

// 从 AVCC/HVCC 负载中提取参数集（用于无带外参数集但关键帧带内携带参数集的场景）。
void extract_avcc_parameter_sets(std::span<const std::uint8_t> input, CodecKind codec,
                                 std::vector<std::vector<std::uint8_t>>& out) {
  std::size_t pos = 0;
  while (pos + 4 <= input.size()) {
    const std::size_t len = (static_cast<std::size_t>(input[pos]) << 24) |
                            (static_cast<std::size_t>(input[pos + 1]) << 16) |
                            (static_cast<std::size_t>(input[pos + 2]) << 8) |
                            static_cast<std::size_t>(input[pos + 3]);
    pos += 4;
    if (len == 0 || len > input.size() - pos) {
      return;
    }
    const std::span<const std::uint8_t> nalu = input.subspan(pos, len);
    if (is_parameter_set_nalu(codec, nalu)) {
      out.emplace_back(nalu.begin(), nalu.end());
    }
    pos += len;
  }
}

std::size_t nv12_compact_bytes(std::uint32_t width, std::uint32_t height) noexcept {
  const std::size_t y_bytes = static_cast<std::size_t>(width) * height;
  const std::size_t uv_row = ((static_cast<std::size_t>(width) + 1U) / 2U) * 2U;
  const std::size_t uv_rows = (static_cast<std::size_t>(height) + 1U) / 2U;
  return y_bytes + uv_row * uv_rows;
}

bool copy_cvpixelbuffer_nv12(CVPixelBufferRef pixel_buffer, std::uint32_t width,
                             std::uint32_t height, std::uint8_t* destination) noexcept {
  if (CVPixelBufferLockBaseAddress(pixel_buffer, kCVPixelBufferLock_ReadOnly) !=
      kCVReturnSuccess) {
    return false;
  }

  bool ok = false;
  if (CVPixelBufferIsPlanar(pixel_buffer) && CVPixelBufferGetPlaneCount(pixel_buffer) >= 2) {
    const auto* y_src =
        static_cast<const std::uint8_t*>(CVPixelBufferGetBaseAddressOfPlane(pixel_buffer, 0));
    const auto* uv_src =
        static_cast<const std::uint8_t*>(CVPixelBufferGetBaseAddressOfPlane(pixel_buffer, 1));
    const std::size_t y_src_stride = CVPixelBufferGetBytesPerRowOfPlane(pixel_buffer, 0);
    const std::size_t uv_src_stride = CVPixelBufferGetBytesPerRowOfPlane(pixel_buffer, 1);

    const std::size_t y_row_bytes = width;
    const std::size_t y_rows = height;
    const std::size_t uv_row_bytes = ((static_cast<std::size_t>(width) + 1U) / 2U) * 2U;
    const std::size_t uv_rows = (static_cast<std::size_t>(height) + 1U) / 2U;

    if (y_src != nullptr && uv_src != nullptr && y_src_stride >= y_row_bytes &&
        uv_src_stride >= uv_row_bytes) {
      if (y_src_stride == y_row_bytes) {
        std::memcpy(destination, y_src, y_row_bytes * y_rows);
      } else {
        for (std::size_t row = 0; row < y_rows; ++row) {
          std::memcpy(destination + row * y_row_bytes, y_src + row * y_src_stride, y_row_bytes);
        }
      }

      std::uint8_t* uv_dst = destination + y_row_bytes * y_rows;
      if (uv_src_stride == uv_row_bytes) {
        std::memcpy(uv_dst, uv_src, uv_row_bytes * uv_rows);
      } else {
        for (std::size_t row = 0; row < uv_rows; ++row) {
          std::memcpy(uv_dst + row * uv_row_bytes, uv_src + row * uv_src_stride, uv_row_bytes);
        }
      }
      ok = true;
    }
  }

  CVPixelBufferUnlockBaseAddress(pixel_buffer, kCVPixelBufferLock_ReadOnly);
  return ok;
}

struct FrameCallbackContext {
  std::uint64_t generation = 0;
  std::chrono::nanoseconds pts{0};
  std::chrono::steady_clock::time_point submitted_at;
};

}  // namespace

class VideoToolboxVideoDecoder::Impl {
 public:
  explicit Impl(VideoToolboxOptions options) : options_(std::move(options)) {}
  ~Impl() { reset_session(); }

  hal::DecoderCapabilities capabilities() const noexcept {
    return hal::DecoderCapabilities{
        .codec = "h264",
        .max_width = kMaxDimension,
        .max_height = kMaxDimension,
        .max_session_count = 8,
        .supports_adaptive_resolution = true,
    };
  }

  core::Status configure(const hal::DecoderConfig& config) {
    if (config.width == 0 || config.height == 0 || config.width > kMaxDimension ||
        config.height > kMaxDimension) {
      return core::ErrorCode::invalid_argument;
    }
    const CodecKind codec = parse_codec(config.selected_capabilities.codec);
    if (codec == CodecKind::unknown) {
      return core::ErrorCode::unsupported_format;
    }
    if (options_.strict_parameter_sets && config.parameter_sets.empty()) {
      return core::ErrorCode::missing_parameter_sets;
    }

    reset_session();
    codec_ = codec;
    output_color_ = config.output_color;
    prefer_platform_buffer_ = config.prefer_platform_buffer;

    if (!config.parameter_sets.empty()) {
      std::vector<std::vector<std::uint8_t>> ps;
      ps.reserve(config.parameter_sets.size());
      for (const std::span<const std::uint8_t> set : config.parameter_sets) {
        const std::span<const std::uint8_t> clean = strip_start_code(set);
        if (!clean.empty()) {
          ps.emplace_back(clean.begin(), clean.end());
        }
      }
      if (const core::Status created = create_session_from_parameter_sets(ps); !created.ok()) {
        reset_session();
        return created;
      }
      has_parameter_sets_ = true;
    }

    configured_ = true;
    return {};
  }

  core::Status submit(const hal::EncodedPacket& packet) {
    if (!configured_) {
      return core::ErrorCode::not_ready;
    }
    if (packet.data.empty() || packet.kind != hal::StreamKind::video) {
      return core::ErrorCode::invalid_argument;
    }
    if (packet.data.size() > static_cast<std::size_t>(std::numeric_limits<int>::max())) {
      return core::ErrorCode::invalid_argument;
    }
    if (packet.is_key_frame && !has_parameter_sets_) {
      if (!packet.contains_parameter_sets) {
        return core::ErrorCode::missing_parameter_sets;
      }
    }

    // 准备 4 字节长度前缀 AVCC/HVCC 负载。
    std::span<const std::uint8_t> avcc_view;
    std::vector<std::uint8_t> converted_storage;
    std::vector<std::vector<std::uint8_t>> in_band_ps;
    if (packet.bitstream_format == hal::BitstreamFormat::avcc) {
      if (!validate_length_prefixed(packet.data)) {
        return core::ErrorCode::invalid_argument;
      }
      if (!has_parameter_sets_ && packet.is_key_frame) {
        extract_avcc_parameter_sets(packet.data, codec_, in_band_ps);
      }
      avcc_view = packet.data;
    } else {
      std::vector<std::vector<std::uint8_t>>* ps_target =
          (!has_parameter_sets_ && packet.is_key_frame) ? &in_band_ps : nullptr;
      if (!annexb_to_avcc(packet.data, codec_, converted_storage, ps_target)) {
        return core::ErrorCode::invalid_argument;
      }
      avcc_view = std::span<const std::uint8_t>(converted_storage.data(), converted_storage.size());
    }

    if (!has_parameter_sets_) {
      if (in_band_ps.empty()) {
        return packet.is_key_frame ? core::ErrorCode::missing_parameter_sets
                                   : core::ErrorCode::not_ready;
      }
      if (const core::Status created = create_session_from_parameter_sets(in_band_ps);
          !created.ok()) {
        return created;
      }
      has_parameter_sets_ = true;
    }
    if (session_ == nullptr || format_desc_ == nullptr) {
      return core::ErrorCode::not_ready;
    }
    if (avcc_view.empty()) {
      return {};
    }

    // 更新 B 帧重排深度估计：无 B 帧流保持 0 帧延迟，含 B 帧流按实际重排跨度自动扩展。
    update_reorder_depth(packet.pts, packet.dts);

    CMBlockBufferRef block_buffer = nullptr;
    OSStatus status = CMBlockBufferCreateWithMemoryBlock(
        kCFAllocatorDefault, nullptr, avcc_view.size(), kCFAllocatorDefault, nullptr, 0,
        avcc_view.size(), kCMBlockBufferAssureMemoryNowFlag, &block_buffer);
    if (status != kCMBlockBufferNoErr || block_buffer == nullptr) {
      log_osstatus("CMBlockBufferCreateWithMemoryBlock", status);
      return core::ErrorCode::decode_failed;
    }
    status = CMBlockBufferReplaceDataBytes(avcc_view.data(), block_buffer, 0, avcc_view.size());
    if (status != kCMBlockBufferNoErr) {
      CFRelease(block_buffer);
      log_osstatus("CMBlockBufferReplaceDataBytes", status);
      return core::ErrorCode::decode_failed;
    }

    CMSampleTimingInfo timing{};
    timing.duration = kCMTimeInvalid;
    timing.presentationTimeStamp = CMTimeMake(packet.pts.count(), kNanosecondsTimescale);
    timing.decodeTimeStamp = CMTimeMake(packet.dts.count(), kNanosecondsTimescale);
    const std::size_t sample_size = avcc_view.size();

    CMSampleBufferRef sample_buffer = nullptr;
    status = CMSampleBufferCreateReady(kCFAllocatorDefault, block_buffer, format_desc_, 1, 1,
                                       &timing, 1, &sample_size, &sample_buffer);
    CFRelease(block_buffer);
    if (status != noErr || sample_buffer == nullptr) {
      log_osstatus("CMSampleBufferCreateReady", status);
      return core::ErrorCode::decode_failed;
    }

    std::uint64_t current_gen = 0;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      current_gen = generation_;
      in_flight_pts_.insert(packet.pts.count());
    }

    auto* ctx = new FrameCallbackContext{current_gen, packet.pts, std::chrono::steady_clock::now()};
    const VTDecodeFrameFlags decode_flags = kVTDecodeFrame_EnableAsynchronousDecompression |
                                            kVTDecodeFrame_EnableTemporalProcessing;
    VTDecodeInfoFlags info_flags = 0;
    status = VTDecompressionSessionDecodeFrame(session_, sample_buffer, decode_flags, ctx,
                                               &info_flags);
    CFRelease(sample_buffer);
    if (status != noErr) {
      delete ctx;
      {
        std::lock_guard<std::mutex> lock(mutex_);
        if (auto it = in_flight_pts_.find(packet.pts.count()); it != in_flight_pts_.end()) {
          in_flight_pts_.erase(it);
        }
      }
      log_osstatus("VTDecompressionSessionDecodeFrame", status);
      return core::ErrorCode::decode_failed;
    }
    return {};
  }

  core::Status signal_end_of_stream() {
    if (!configured_) {
      return core::ErrorCode::not_ready;
    }
    eos_signaled_ = true;
    return {};
  }

  core::Expected<hal::DecodedFrame> retrieve(const core::VideoToken& token) {
    if (!configured_) {
      return core::ErrorCode::not_ready;
    }
    if (token.cancelled()) {
      return core::ErrorCode::cancelled;
    }

    // 流尾排空：通知 VideoToolbox 吐出所有延迟帧并等待异步回调全部收束。
    if (eos_signaled_ && !eos_drained_) {
      if (session_ != nullptr) {
        VTDecompressionSessionFinishDelayedFrames(session_);
        VTDecompressionSessionWaitForAsynchronousFrames(session_);
      }
      eos_drained_ = true;
    }

    std::unique_lock<std::mutex> lock(mutex_);
    const std::size_t threshold = eos_drained_ ? 0 : reorder_depth_;

    for (;;) {
      if (token.cancelled()) {
        return core::ErrorCode::cancelled;
      }
      if (async_error_ != noErr) {
        return core::ErrorCode::decode_failed;
      }

      const std::size_t total_buffered = ready_frames_.size() + in_flight_pts_.size();
      if (!ready_frames_.empty()) {
        const std::int64_t lowest_ready = ready_frames_.begin()->first;
        const bool no_earlier_in_flight =
            in_flight_pts_.empty() || lowest_ready <= *in_flight_pts_.begin();
        if (no_earlier_in_flight && (eos_drained_ || total_buffered > threshold)) {
          auto node = ready_frames_.begin();
          hal::DecodedFrame decoded = std::move(node->second);
          ready_frames_.erase(node);
          latency_.store(decoded.decode_latency.count(), std::memory_order_relaxed);
          return decoded;
        }
      }

      if (eos_drained_) {
        return core::ErrorCode::container_eof;
      }

      // 尚未积累到超过 B 帧重排深度，且没有足够在途帧能产出结果：立即返回 not_ready，
      // 让上层继续提交下一包，保持 Apple Media Engine 满流水线运转。
      if (in_flight_pts_.empty() || total_buffered <= threshold) {
        return core::ErrorCode::not_ready;
      }

      // 有在途帧正在硬件解码且完成后必然可出帧：短暂等待回调唤醒（同时响应 cancel）。
      cv_.wait_for(lock, std::chrono::milliseconds(5));
    }
  }

  core::Status flush() {
    if (!configured_) {
      return {};
    }
    {
      std::lock_guard<std::mutex> lock(mutex_);
      ++generation_;
      async_error_ = noErr;
    }
    if (session_ != nullptr) {
      // 刷新硬件解码管线但保留 VTDecompressionSession 实例，避免每次 Seek/倒放切 GOP 重建开销。
      VTDecompressionSessionFinishDelayedFrames(session_);
      VTDecompressionSessionWaitForAsynchronousFrames(session_);
    }
    {
      std::lock_guard<std::mutex> lock(mutex_);
      ready_frames_.clear();
      in_flight_pts_.clear();
      async_error_ = noErr;
    }
    eos_signaled_ = false;
    eos_drained_ = false;
    recent_submitted_pts_.clear();
    have_submitted_pts_ = false;
    max_submitted_pts_ = std::chrono::nanoseconds::zero();
    // 保留 has_b_frames_ 与 reorder_depth_ 跨 GOP 记忆，避免倒放切段后首几个 P 帧误判为无 B 帧。
    return {};
  }

  std::chrono::nanoseconds latency() const noexcept {
    return std::chrono::nanoseconds{latency_.load(std::memory_order_relaxed)};
  }

  bool using_hardware_decoder() const noexcept { return using_hardware_; }

 private:
  static void output_callback(void* decompression_output_ref_con, void* source_frame_ref_con,
                              OSStatus status, VTDecodeInfoFlags info_flags,
                              CVImageBufferRef image_buffer, CMTime presentation_time_stamp,
                              CMTime /*presentation_duration*/) {
    auto* self = static_cast<Impl*>(decompression_output_ref_con);
    std::unique_ptr<FrameCallbackContext> ctx(
        static_cast<FrameCallbackContext*>(source_frame_ref_con));
    if (self == nullptr || !ctx) {
      return;
    }
    self->handle_decoded_frame(*ctx, status, info_flags, image_buffer, presentation_time_stamp);
  }

  void handle_decoded_frame(const FrameCallbackContext& ctx, OSStatus status,
                            VTDecodeInfoFlags info_flags, CVImageBufferRef image_buffer,
                            CMTime presentation_time_stamp) {
    const std::int64_t submitted_pts_ns = ctx.pts.count();
    {
      std::lock_guard<std::mutex> lock(mutex_);
      if (ctx.generation != generation_) {
        // 已 flush/重置的旧代次回调：直接丢弃。
        return;
      }
      if (auto it = in_flight_pts_.find(submitted_pts_ns); it != in_flight_pts_.end()) {
        in_flight_pts_.erase(it);
      }
      if (status != noErr) {
        log_osstatus("VTDecompressionOutputCallback", status);
        if (async_error_ == noErr) {
          async_error_ = status;
        }
        cv_.notify_all();
        return;
      }
      if ((info_flags & kVTDecodeInfo_FrameDropped) != 0 || image_buffer == nullptr) {
        cv_.notify_all();
        return;
      }
    }

    auto* pixel_buffer = static_cast<CVPixelBufferRef>(image_buffer);
    const auto width = static_cast<std::uint32_t>(CVPixelBufferGetWidth(pixel_buffer));
    const auto height = static_cast<std::uint32_t>(CVPixelBufferGetHeight(pixel_buffer));
    if (width == 0 || height == 0) {
      cv_.notify_all();
      return;
    }

    core::BufferHandle handle;
    hal::TextureKind out_texture_kind = hal::TextureKind::cpu_buffer;
    if (prefer_platform_buffer_) {
      // 零拷贝路径：直接持有 CVPixelBufferRef 交给 Metal CVMetalTextureCache，省去整帧 NV12 memcpy。
      {
        std::lock_guard<std::mutex> pool_lock(pool_mutex_);
        if (!cv_pool_) {
          core::BufferTraits traits;
          traits.create = []() -> void* { return new CvPixelBufferBox{}; };
          traits.destroy = [](void* p) {
            auto* box = static_cast<CvPixelBufferBox*>(p);
            if (box->pixel_buffer != nullptr) {
              CVPixelBufferRelease(box->pixel_buffer);
              box->pixel_buffer = nullptr;
            }
            delete box;
          };
          traits.reset = [](void* p) {
            auto* box = static_cast<CvPixelBufferBox*>(p);
            if (box->pixel_buffer != nullptr) {
              CVPixelBufferRelease(box->pixel_buffer);
              box->pixel_buffer = nullptr;
            }
          };
          traits.payload_size = 0;
          cv_pool_ = std::make_unique<core::FrameBufferPool>(std::move(traits), kFramePoolRetained);
        }
        handle = cv_pool_->acquire();
      }
      if (!handle.valid()) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (ctx.generation == generation_ && async_error_ == noErr) {
          async_error_ = kCVReturnAllocationFailed;
        }
        cv_.notify_all();
        return;
      }
      auto* box = handle.as<CvPixelBufferBox>();
      box->pixel_buffer = CVPixelBufferRetain(pixel_buffer);
      out_texture_kind = hal::TextureKind::platform_buffer;
    } else {
      // 获取或按需重建紧凑 NV12 帧池（池操作加 pool_mutex_，NV12 拷贝在锁外完成）。
      {
        std::lock_guard<std::mutex> pool_lock(pool_mutex_);
        if (!pool_ || pool_width_ != width || pool_height_ != height) {
          pool_width_ = width;
          pool_height_ = height;
          pool_ = std::make_unique<core::FrameBufferPool>(
              core::byte_buffer_traits(nv12_compact_bytes(width, height)), kFramePoolRetained);
        }
        handle = pool_->acquire();
      }
      if (!handle.valid()) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (ctx.generation == generation_ && async_error_ == noErr) {
          async_error_ = kCVReturnAllocationFailed;
        }
        cv_.notify_all();
        return;
      }

      if (!copy_cvpixelbuffer_nv12(pixel_buffer, width, height,
                                   static_cast<std::uint8_t*>(handle.data()))) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (ctx.generation == generation_ && async_error_ == noErr) {
          async_error_ = kCVReturnError;
        }
        cv_.notify_all();
        return;
      }
    }

    std::int64_t pts_ns = submitted_pts_ns;
    if (CMTIME_IS_NUMERIC(presentation_time_stamp)) {
      const CMTime scaled =
          CMTimeConvertScale(presentation_time_stamp, kNanosecondsTimescale,
                             kCMTimeRoundingMethod_Default);
      if (CMTIME_IS_NUMERIC(scaled)) {
        pts_ns = scaled.value;
      }
    }

    hal::ColorInfo color = output_color_;
    const OSType pix_fmt = CVPixelBufferGetPixelFormatType(pixel_buffer);
    if (color.range == hal::ColorRange::unspecified) {
      color.range = (pix_fmt == kCVPixelFormatType_420YpCbCr8BiPlanarFullRange)
                        ? hal::ColorRange::full
                        : hal::ColorRange::limited;
    }
    if (color.bit_depth == hal::BitDepth::unknown) {
      color.bit_depth = hal::BitDepth::bit8;
    }

    hal::DecodedFrame decoded;
    decoded.frame = core::FrameRef(std::move(handle));
    decoded.pts = std::chrono::nanoseconds{pts_ns};
    decoded.completion_fence = 0;
    decoded.color = color;
    decoded.width = width;
    decoded.height = height;
    decoded.pixel_format = hal::DecodedPixelFormat::nv12;
    decoded.texture_kind = out_texture_kind;
    decoded.decode_latency = std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now() - ctx.submitted_at);

    {
      std::lock_guard<std::mutex> lock(mutex_);
      if (ctx.generation != generation_) {
        return;
      }
      ready_frames_.emplace(pts_ns, std::move(decoded));
    }
    cv_.notify_all();
  }

  void update_reorder_depth(std::chrono::nanoseconds pts, std::chrono::nanoseconds dts) {
    if (pts > dts + std::chrono::milliseconds(1) ||
        (have_submitted_pts_ && pts < max_submitted_pts_)) {
      has_b_frames_ = true;
    }
    if (!have_submitted_pts_ || pts > max_submitted_pts_) {
      max_submitted_pts_ = pts;
      have_submitted_pts_ = true;
    }

    if (has_b_frames_) {
      std::size_t future_count = 0;
      for (const std::int64_t prev_pts : recent_submitted_pts_) {
        if (prev_pts > pts.count()) {
          ++future_count;
        }
      }
      const std::size_t needed = std::min(kMaxReorderDepth,
                                          std::max(kDefaultBFrameReorderDepth, future_count + 1));
      reorder_depth_ = std::max(reorder_depth_, needed);
    }

    recent_submitted_pts_.push_back(pts.count());
    if (recent_submitted_pts_.size() > kMaxReorderDepth) {
      recent_submitted_pts_.pop_front();
    }
  }

  core::Status create_session_from_parameter_sets(
      const std::vector<std::vector<std::uint8_t>>& sets) {
    if (sets.empty()) {
      return core::ErrorCode::missing_parameter_sets;
    }

    std::vector<const std::uint8_t*> ptrs;
    std::vector<std::size_t> sizes;
    ptrs.reserve(sets.size());
    sizes.reserve(sets.size());
    for (const auto& set : sets) {
      if (set.empty()) {
        continue;
      }
      ptrs.push_back(set.data());
      sizes.push_back(set.size());
    }
    if (ptrs.empty()) {
      return core::ErrorCode::missing_parameter_sets;
    }

    CMVideoFormatDescriptionRef desc = nullptr;
    OSStatus status = noErr;
    if (codec_ == CodecKind::h264) {
      status = CMVideoFormatDescriptionCreateFromH264ParameterSets(
          kCFAllocatorDefault, ptrs.size(), ptrs.data(), sizes.data(), 4, &desc);
    } else if (codec_ == CodecKind::hevc) {
      status = CMVideoFormatDescriptionCreateFromHEVCParameterSets(
          kCFAllocatorDefault, ptrs.size(), ptrs.data(), sizes.data(), 4, nullptr, &desc);
    } else {
      return core::ErrorCode::unsupported_format;
    }
    if (status != noErr || desc == nullptr) {
      log_osstatus("CMVideoFormatDescriptionCreate", status);
      return core::ErrorCode::decode_failed;
    }

    // 目标像素格式：Apple 硬件原生 NV12（420v / 420f）+ IOSurface 支持。
    const std::int32_t cv_pix_fmt =
        (output_color_.range == hal::ColorRange::full)
            ? static_cast<std::int32_t>(kCVPixelFormatType_420YpCbCr8BiPlanarFullRange)
            : static_cast<std::int32_t>(kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange);
    CFNumberRef pix_fmt_num = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &cv_pix_fmt);
    CFDictionaryRef empty_dict =
        CFDictionaryCreate(kCFAllocatorDefault, nullptr, nullptr, 0,
                           &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);

    const void* dst_keys[] = {kCVPixelBufferPixelFormatTypeKey,
                              kCVPixelBufferIOSurfacePropertiesKey};
    const void* dst_vals[] = {pix_fmt_num, empty_dict};
    CFDictionaryRef dst_attrs =
        CFDictionaryCreate(kCFAllocatorDefault, dst_keys, dst_vals, 2,
                           &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    CFRelease(pix_fmt_num);
    CFRelease(empty_dict);

    CFDictionaryRef decoder_spec = nullptr;
#if !TARGET_OS_IPHONE
    if (options_.require_hardware) {
      const void* spec_keys[] = {
          kVTVideoDecoderSpecification_EnableHardwareAcceleratedVideoDecoder,
          kVTVideoDecoderSpecification_RequireHardwareAcceleratedVideoDecoder};
      const void* spec_vals[] = {kCFBooleanTrue, kCFBooleanTrue};
      decoder_spec =
          CFDictionaryCreate(kCFAllocatorDefault, spec_keys, spec_vals, 2,
                             &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    } else {
      const void* spec_keys[] = {
          kVTVideoDecoderSpecification_EnableHardwareAcceleratedVideoDecoder};
      const void* spec_vals[] = {kCFBooleanTrue};
      decoder_spec =
          CFDictionaryCreate(kCFAllocatorDefault, spec_keys, spec_vals, 1,
                             &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    }
#endif

    VTDecompressionOutputCallbackRecord callback_record{};
    callback_record.decompressionOutputCallback = &Impl::output_callback;
    callback_record.decompressionOutputRefCon = this;

    VTDecompressionSessionRef session = nullptr;
    status = VTDecompressionSessionCreate(kCFAllocatorDefault, desc, decoder_spec, dst_attrs,
                                          &callback_record, &session);
    if (decoder_spec != nullptr) {
      CFRelease(decoder_spec);
    }
    CFRelease(dst_attrs);
    if (status != noErr || session == nullptr) {
      CFRelease(desc);
      log_osstatus("VTDecompressionSessionCreate", status);
      return core::ErrorCode::decode_failed;
    }

    using_hardware_ = false;
#if !TARGET_OS_IPHONE
    CFBooleanRef hw_used = nullptr;
    if (VTSessionCopyProperty(session, kVTDecompressionPropertyKey_UsingHardwareAcceleratedVideoDecoder,
                              kCFAllocatorDefault, &hw_used) == noErr &&
        hw_used != nullptr) {
      using_hardware_ = CFBooleanGetValue(hw_used);
      CFRelease(hw_used);
    }
#else
    using_hardware_ = true;
#endif

    format_desc_ = desc;
    session_ = session;
    return {};
  }

  void reset_session() noexcept {
    {
      std::lock_guard<std::mutex> lock(mutex_);
      ++generation_;
    }
    if (session_ != nullptr) {
      VTDecompressionSessionInvalidate(session_);
      CFRelease(session_);
      session_ = nullptr;
    }
    if (format_desc_ != nullptr) {
      CFRelease(format_desc_);
      format_desc_ = nullptr;
    }
    {
      std::lock_guard<std::mutex> lock(mutex_);
      ready_frames_.clear();
      in_flight_pts_.clear();
      async_error_ = noErr;
    }
    {
      std::lock_guard<std::mutex> pool_lock(pool_mutex_);
      pool_.reset();
      pool_width_ = 0;
      pool_height_ = 0;
    }
    configured_ = false;
    has_parameter_sets_ = false;
    using_hardware_ = false;
    eos_signaled_ = false;
    eos_drained_ = false;
    codec_ = CodecKind::unknown;
    has_b_frames_ = false;
    reorder_depth_ = 0;
    have_submitted_pts_ = false;
    max_submitted_pts_ = std::chrono::nanoseconds::zero();
    recent_submitted_pts_.clear();
    latency_.store(0, std::memory_order_relaxed);
  }

  void log_osstatus(const char* operation, OSStatus status) const {
    options_.tracer.logf(core::LogLevel::error, core::TraceContext{},
                         "videotoolbox: %s failed: OSStatus=%d", operation,
                         static_cast<int>(status));
  }

  VideoToolboxOptions options_;
  bool configured_ = false;
  bool has_parameter_sets_ = false;
  bool using_hardware_ = false;
  bool eos_signaled_ = false;
  bool eos_drained_ = false;
  CodecKind codec_ = CodecKind::unknown;
  hal::ColorInfo output_color_;
  bool prefer_platform_buffer_ = false;

  CMVideoFormatDescriptionRef format_desc_ = nullptr;
  VTDecompressionSessionRef session_ = nullptr;

  bool has_b_frames_ = false;
  std::size_t reorder_depth_ = 0;
  bool have_submitted_pts_ = false;
  std::chrono::nanoseconds max_submitted_pts_{0};
  std::deque<std::int64_t> recent_submitted_pts_;

  mutable std::mutex mutex_;
  std::condition_variable cv_;
  std::uint64_t generation_ = 0;
  OSStatus async_error_ = noErr;
  std::multiset<std::int64_t> in_flight_pts_;
  std::multimap<std::int64_t, hal::DecodedFrame> ready_frames_;

  std::mutex pool_mutex_;
  std::unique_ptr<core::FrameBufferPool> pool_;
  std::unique_ptr<core::FrameBufferPool> cv_pool_;
  std::uint32_t pool_width_ = 0;
  std::uint32_t pool_height_ = 0;

  std::atomic<std::int64_t> latency_{0};
};

VideoToolboxVideoDecoder::VideoToolboxVideoDecoder(VideoToolboxOptions options)
    : impl_(std::make_unique<Impl>(std::move(options))) {}

VideoToolboxVideoDecoder::~VideoToolboxVideoDecoder() = default;

hal::DecoderCapabilities VideoToolboxVideoDecoder::query_capabilities() const noexcept {
  return impl_->capabilities();
}

core::Status VideoToolboxVideoDecoder::configure(const hal::DecoderConfig& config) {
  return impl_->configure(config);
}

core::Status VideoToolboxVideoDecoder::submit_packet(const hal::EncodedPacket& packet) {
  return impl_->submit(packet);
}

core::Task<core::Expected<hal::DecodedFrame>> VideoToolboxVideoDecoder::retrieve(
    const core::VideoToken& token) {
  co_return impl_->retrieve(token);
}

core::Status VideoToolboxVideoDecoder::signal_end_of_stream() {
  return impl_->signal_end_of_stream();
}

core::Status VideoToolboxVideoDecoder::flush() { return impl_->flush(); }

std::chrono::nanoseconds VideoToolboxVideoDecoder::latency() const noexcept {
  return impl_->latency();
}

bool VideoToolboxVideoDecoder::using_hardware_decoder() const noexcept {
  return impl_->using_hardware_decoder();
}

}  // namespace mediaflow::platform::apple
