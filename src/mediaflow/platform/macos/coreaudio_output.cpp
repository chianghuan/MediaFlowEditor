// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#include "mediaflow/platform/macos/coreaudio_output.hpp"

#include <AudioToolbox/AudioQueue.h>
#include <CoreAudio/CoreAudio.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <span>

namespace mediaflow::platform::macos {
namespace {

constexpr std::size_t kBufferCount = 3;
// 单块缓冲约 15ms，3 块合计 ~45ms，兼顾抗抖动与低延迟。
constexpr std::uint32_t kBufferDurationMs = 15;
constexpr std::uint32_t kMinBufferFrames = 256;

AudioStreamBasicDescription make_float_asbd(const hal::AudioOutputConfig& config) noexcept {
  AudioStreamBasicDescription desc{};
  desc.mSampleRate = static_cast<Float64>(config.sample_rate);
  desc.mFormatID = kAudioFormatLinearPCM;
  desc.mFormatFlags = kAudioFormatFlagIsFloat | kAudioFormatFlagIsPacked;
  desc.mFramesPerPacket = 1;
  desc.mChannelsPerFrame = config.channel_count;
  desc.mBitsPerChannel = 32;
  desc.mBytesPerFrame = config.channel_count * static_cast<UInt32>(sizeof(float));
  desc.mBytesPerPacket = desc.mBytesPerFrame;
  return desc;
}

std::int64_t query_hardware_latency_ns() noexcept {
  AudioDeviceID device_id = kAudioObjectUnknown;
  UInt32 size = sizeof(device_id);
  const AudioObjectPropertyAddress default_addr{
      kAudioHardwarePropertyDefaultOutputDevice,
      kAudioObjectPropertyScopeGlobal,
      kAudioObjectPropertyElementMain,
  };
  if (AudioObjectGetPropertyData(kAudioObjectSystemObject, &default_addr, 0, nullptr, &size,
                                 &device_id) != noErr ||
      device_id == kAudioObjectUnknown) {
    return 0;
  }

  Float64 nominal_rate = 0.0;
  size = sizeof(nominal_rate);
  const AudioObjectPropertyAddress rate_addr{
      kAudioDevicePropertyNominalSampleRate,
      kAudioObjectPropertyScopeGlobal,
      kAudioObjectPropertyElementMain,
  };
  if (AudioObjectGetPropertyData(device_id, &rate_addr, 0, nullptr, &size, &nominal_rate) !=
          noErr ||
      nominal_rate <= 0.0) {
    return 0;
  }

  UInt32 latency_frames = 0;
  size = sizeof(latency_frames);
  const AudioObjectPropertyAddress latency_addr{
      kAudioDevicePropertyLatency,
      kAudioDevicePropertyScopeOutput,
      kAudioObjectPropertyElementMain,
  };
  (void)AudioObjectGetPropertyData(device_id, &latency_addr, 0, nullptr, &size, &latency_frames);

  UInt32 safety_offset = 0;
  size = sizeof(safety_offset);
  const AudioObjectPropertyAddress safety_addr{
      kAudioDevicePropertySafetyOffset,
      kAudioDevicePropertyScopeOutput,
      kAudioObjectPropertyElementMain,
  };
  (void)AudioObjectGetPropertyData(device_id, &safety_addr, 0, nullptr, &size, &safety_offset);

  UInt32 io_buffer_frames = 0;
  size = sizeof(io_buffer_frames);
  const AudioObjectPropertyAddress buffer_addr{
      kAudioDevicePropertyBufferFrameSize,
      kAudioDevicePropertyScopeOutput,
      kAudioObjectPropertyElementMain,
  };
  (void)AudioObjectGetPropertyData(device_id, &buffer_addr, 0, nullptr, &size, &io_buffer_frames);

  const std::uint64_t total_frames =
      static_cast<std::uint64_t>(latency_frames) + safety_offset + io_buffer_frames;
  return static_cast<std::int64_t>(static_cast<long double>(total_frames) * 1'000'000'000.0L /
                                   static_cast<long double>(nominal_rate));
}

}  // namespace

class DesktopAudioOutput::Impl {
 public:
  Impl() = default;
  ~Impl() { close(); }

  core::Status open(const hal::AudioOutputConfig& config) {
    if (config.sample_rate == 0 || config.channel_count == 0 || config.channel_count > 8) {
      return core::ErrorCode::invalid_argument;
    }
    close();

    const AudioStreamBasicDescription asbd = make_float_asbd(config);
    AudioQueueRef queue = nullptr;
    // inCallbackRunLoop 传 nullptr：让 AudioToolbox 在内部专用音频线程调度回调，
    // 不依赖宿主 RunLoop，也不与 UI 主线程互相阻塞。
    const OSStatus status =
        AudioQueueNewOutput(&asbd, &Impl::audio_callback, this, nullptr, nullptr, 0, &queue);
    if (status != noErr || queue == nullptr) {
      return core::ErrorCode::audio_failed;
    }

    const std::uint32_t frames =
        std::max(kMinBufferFrames, (config.sample_rate * kBufferDurationMs) / 1000U);
    const UInt32 bytes = frames * asbd.mBytesPerFrame;

    std::array<AudioQueueBufferRef, kBufferCount> buffers{};
    for (std::size_t index = 0; index < kBufferCount; ++index) {
      if (AudioQueueAllocateBuffer(queue, bytes, &buffers[index]) != noErr ||
          buffers[index] == nullptr) {
        (void)AudioQueueDispose(queue, true);
        return core::ErrorCode::audio_failed;
      }
    }

    queue_ = queue;
    buffers_ = buffers;
    buffer_frames_ = frames;
    buffer_bytes_ = bytes;
    config_ = config;
    opened_ = true;

    const std::int64_t queued_ns = static_cast<std::int64_t>(
        static_cast<long double>(static_cast<std::uint64_t>(frames) * kBufferCount) *
        1'000'000'000.0L / static_cast<long double>(config.sample_rate));
    const std::int64_t hw_ns = std::max<std::int64_t>(0, query_hardware_latency_ns());
    latency_ns_.store(hw_ns + queued_ns, std::memory_order_release);
    return {};
  }

  core::Status start(hal::AudioFillCallback fill, void* user) {
    if (!opened_ || queue_ == nullptr) {
      return core::ErrorCode::not_ready;
    }
    if (fill == nullptr || running_.load(std::memory_order_acquire)) {
      return core::ErrorCode::invalid_argument;
    }

    fill_ = fill;
    user_ = user;
    running_.store(true, std::memory_order_release);

    const std::size_t sample_count =
        static_cast<std::size_t>(buffer_frames_) * static_cast<std::size_t>(config_.channel_count);
    for (AudioQueueBufferRef buffer : buffers_) {
      fill_(user_, std::span<float>(static_cast<float*>(buffer->mAudioData), sample_count));
      buffer->mAudioDataByteSize = buffer_bytes_;
      if (AudioQueueEnqueueBuffer(queue_, buffer, 0, nullptr) != noErr) {
        running_.store(false, std::memory_order_release);
        (void)AudioQueueReset(queue_);
        return core::ErrorCode::audio_failed;
      }
    }

    if (AudioQueueStart(queue_, nullptr) != noErr) {
      running_.store(false, std::memory_order_release);
      (void)AudioQueueReset(queue_);
      return core::ErrorCode::audio_failed;
    }
    return {};
  }

  void stop() noexcept {
    if (!opened_ || queue_ == nullptr || !running_.load(std::memory_order_acquire)) {
      return;
    }
    running_.store(false, std::memory_order_release);
    // inImmediate = true：同步停止，保证返回前不会再有进行中的回调访问 fill_/user_。
    (void)AudioQueueStop(queue_, true);
    (void)AudioQueueReset(queue_);
  }

  std::chrono::nanoseconds device_latency() const noexcept {
    return std::chrono::nanoseconds{latency_ns_.load(std::memory_order_acquire)};
  }

  hal::AudioOutputConfig format() const noexcept {
    return opened_ ? config_ : hal::AudioOutputConfig{};
  }

  void close() noexcept {
    stop();
    if (queue_ != nullptr) {
      (void)AudioQueueDispose(queue_, true);
      queue_ = nullptr;
    }
    buffers_.fill(nullptr);
    buffer_frames_ = 0;
    buffer_bytes_ = 0;
    opened_ = false;
    fill_ = nullptr;
    user_ = nullptr;
    latency_ns_.store(0, std::memory_order_release);
  }

 private:
  static void audio_callback(void* user_data, AudioQueueRef queue, AudioQueueBufferRef buffer) {
    auto* self = static_cast<Impl*>(user_data);
    if (self == nullptr || !self->running_.load(std::memory_order_acquire)) {
      return;
    }
    const std::size_t sample_count = static_cast<std::size_t>(self->buffer_frames_) *
                                     static_cast<std::size_t>(self->config_.channel_count);
    self->fill_(self->user_,
                std::span<float>(static_cast<float*>(buffer->mAudioData), sample_count));
    buffer->mAudioDataByteSize = self->buffer_bytes_;
    (void)AudioQueueEnqueueBuffer(queue, buffer, 0, nullptr);
  }

  AudioQueueRef queue_ = nullptr;
  std::array<AudioQueueBufferRef, kBufferCount> buffers_{};
  std::uint32_t buffer_frames_ = 0;
  UInt32 buffer_bytes_ = 0;
  hal::AudioOutputConfig config_{};
  std::atomic<std::int64_t> latency_ns_{0};
  std::atomic<bool> running_{false};
  bool opened_ = false;
  hal::AudioFillCallback fill_ = nullptr;
  void* user_ = nullptr;
};

DesktopAudioOutput::DesktopAudioOutput() : impl_(std::make_unique<Impl>()) {}
DesktopAudioOutput::~DesktopAudioOutput() = default;

core::Status DesktopAudioOutput::open(const hal::AudioOutputConfig& config) {
  return impl_->open(config);
}
core::Status DesktopAudioOutput::start(hal::AudioFillCallback fill, void* user) {
  return impl_->start(fill, user);
}
void DesktopAudioOutput::stop() noexcept { impl_->stop(); }
std::chrono::nanoseconds DesktopAudioOutput::device_latency() const noexcept {
  return impl_->device_latency();
}
hal::AudioOutputConfig DesktopAudioOutput::format() const noexcept { return impl_->format(); }
void DesktopAudioOutput::close() noexcept { impl_->close(); }

}  // namespace mediaflow::platform::macos
