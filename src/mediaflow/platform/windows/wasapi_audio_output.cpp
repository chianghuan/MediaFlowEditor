// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#include "mediaflow/platform/windows/wasapi_audio_output.hpp"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <audioclient.h>
#include <mmdeviceapi.h>
#include <mmreg.h>
#include <ksmedia.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <span>
#include <thread>

namespace mediaflow::platform::windows {
namespace {

#ifndef AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM
constexpr DWORD kStreamFlagAutoConvertPcm = 0x80000000U;
#else
constexpr DWORD kStreamFlagAutoConvertPcm = AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM;
#endif

#ifndef AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY
constexpr DWORD kStreamFlagSrcDefaultQuality = 0x08000000U;
#else
constexpr DWORD kStreamFlagSrcDefaultQuality = AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY;
#endif

// 标准 COM / WASAPI GUID（独立定义以避免 MinGW 与 MSVC 之间 __uuidof / uuid 库差异）。
constexpr GUID kClsidMmDeviceEnumerator = {
    0xbcde0395, 0xe52f, 0x467c, {0x8e, 0x3d, 0xc4, 0x57, 0x92, 0x91, 0x69, 0x2e}};
constexpr GUID kIidImmDeviceEnumerator = {
    0xa95664d2, 0x9614, 0x4f35, {0xa7, 0x46, 0xde, 0x8d, 0xb6, 0x36, 0x17, 0xe6}};
constexpr GUID kIidIAudioClient = {
    0x1cb9ad4c, 0xdbfa, 0x4c32, {0xb1, 0x78, 0xc2, 0xf5, 0x68, 0xa7, 0x03, 0xb2}};
constexpr GUID kIidIAudioRenderClient = {
    0xf294acfc, 0x3146, 0x4483, {0xa7, 0xbf, 0xad, 0xdc, 0xa7, 0xc2, 0x60, 0xe2}};
constexpr GUID kSubtypeIeeeFloat = {
    0x00000003, 0x0000, 0x0010, {0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71}};

// 请求 40ms 共享模式硬件缓冲（单位 100ns REFTIME）。
constexpr REFERENCE_TIME kRequestedBufferDuration = 400'000;

WAVEFORMATEXTENSIBLE make_float_format(const hal::AudioOutputConfig& config) noexcept {
  WAVEFORMATEXTENSIBLE fmt{};
  fmt.Format.wFormatTag = WAVE_FORMAT_EXTENSIBLE;
  fmt.Format.nChannels = static_cast<WORD>(config.channel_count);
  fmt.Format.nSamplesPerSec = static_cast<DWORD>(config.sample_rate);
  fmt.Format.wBitsPerSample = 32;
  fmt.Format.nBlockAlign = static_cast<WORD>(config.channel_count * sizeof(float));
  fmt.Format.nAvgBytesPerSec = fmt.Format.nSamplesPerSec * fmt.Format.nBlockAlign;
  fmt.Format.cbSize = sizeof(WAVEFORMATEXTENSIBLE) - sizeof(WAVEFORMATEX);
  fmt.Samples.wValidBitsPerSample = 32;
  fmt.dwChannelMask = config.channel_count == 1 ? SPEAKER_FRONT_CENTER
                                                : (SPEAKER_FRONT_LEFT | SPEAKER_FRONT_RIGHT);
  fmt.SubFormat = kSubtypeIeeeFloat;
  return fmt;
}

template <class T>
void safe_release(T*& ptr) noexcept {
  if (ptr != nullptr) {
    ptr->Release();
    ptr = nullptr;
  }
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

    control_event_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (control_event_ == nullptr) {
      return core::ErrorCode::audio_failed;
    }

    config_ = config;
    quit_ = false;
    open_done_ = false;
    open_status_ = core::ErrorCode::audio_failed;

    thread_ = std::thread([this] { run(); });

    std::unique_lock<std::mutex> lock(mutex_);
    cv_.wait(lock, [this] { return open_done_; });
    const core::Status status = open_status_;
    lock.unlock();

    if (!status.ok()) {
      close();
      return status;
    }
    opened_ = true;
    return {};
  }

  core::Status start(hal::AudioFillCallback fill, void* user) {
    if (!opened_) {
      return core::ErrorCode::not_ready;
    }
    if (fill == nullptr) {
      return core::ErrorCode::invalid_argument;
    }

    std::unique_lock<std::mutex> lock(mutex_);
    if (running_) {
      return core::ErrorCode::invalid_argument;
    }
    fill_ = fill;
    user_ = user;
    pending_cmd_ = Cmd::start;
    cmd_done_ = false;
    SetEvent(control_event_);
    cv_.wait(lock, [this] { return cmd_done_; });
    return cmd_status_;
  }

  void stop() noexcept {
    if (!opened_) {
      return;
    }
    std::unique_lock<std::mutex> lock(mutex_);
    if (!running_) {
      return;
    }
    pending_cmd_ = Cmd::stop;
    cmd_done_ = false;
    SetEvent(control_event_);
    cv_.wait(lock, [this] { return cmd_done_; });
  }

  std::chrono::nanoseconds device_latency() const noexcept {
    return std::chrono::nanoseconds{latency_ns_.load(std::memory_order_acquire)};
  }

  hal::AudioOutputConfig format() const noexcept {
    return opened_ ? config_ : hal::AudioOutputConfig{};
  }

  void close() noexcept {
    if (thread_.joinable()) {
      {
        std::lock_guard<std::mutex> lock(mutex_);
        quit_ = true;
        pending_cmd_ = Cmd::close;
      }
      if (control_event_ != nullptr) {
        SetEvent(control_event_);
      }
      thread_.join();
    }
    if (control_event_ != nullptr) {
      CloseHandle(control_event_);
      control_event_ = nullptr;
    }
    opened_ = false;
    running_ = false;
    fill_ = nullptr;
    user_ = nullptr;
    latency_ns_.store(0, std::memory_order_release);
  }

 private:
  enum class Cmd : std::uint8_t { none, start, stop, close };

  void run() {
    const HRESULT com_hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    const bool com_owned = SUCCEEDED(com_hr);

    IMMDeviceEnumerator* enumerator = nullptr;
    IMMDevice* device = nullptr;
    IAudioClient* client = nullptr;
    IAudioRenderClient* render_client = nullptr;
    HANDLE audio_event = nullptr;
    UINT32 buffer_frames = 0;

    auto cleanup = [&]() noexcept {
      if (client != nullptr) {
        client->Stop();
      }
      safe_release(render_client);
      safe_release(client);
      safe_release(device);
      safe_release(enumerator);
      if (audio_event != nullptr) {
        CloseHandle(audio_event);
        audio_event = nullptr;
      }
      if (com_owned) {
        CoUninitialize();
      }
    };

    const auto fail_open = [&]() {
      cleanup();
      {
        std::lock_guard<std::mutex> lock(mutex_);
        open_status_ = core::ErrorCode::audio_failed;
        open_done_ = true;
      }
      cv_.notify_all();
    };

    if (FAILED(CoCreateInstance(kClsidMmDeviceEnumerator, nullptr, CLSCTX_ALL,
                                kIidImmDeviceEnumerator,
                                reinterpret_cast<void**>(&enumerator))) ||
        enumerator == nullptr) {
      fail_open();
      return;
    }

    if (FAILED(enumerator->GetDefaultAudioEndpoint(eRender, eConsole, &device)) ||
        device == nullptr) {
      fail_open();
      return;
    }

    if (FAILED(device->Activate(kIidIAudioClient, CLSCTX_ALL, nullptr,
                                reinterpret_cast<void**>(&client))) ||
        client == nullptr) {
      fail_open();
      return;
    }

    WAVEFORMATEXTENSIBLE wf = make_float_format(config_);
    const DWORD stream_flags = AUDCLNT_STREAMFLAGS_EVENTCALLBACK | kStreamFlagAutoConvertPcm |
                               kStreamFlagSrcDefaultQuality;
    HRESULT hr = client->Initialize(AUDCLNT_SHAREMODE_SHARED, stream_flags,
                                    kRequestedBufferDuration, 0, &wf.Format, nullptr);
    if (FAILED(hr)) {
      fail_open();
      return;
    }

    audio_event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (audio_event == nullptr || FAILED(client->SetEventHandle(audio_event))) {
      fail_open();
      return;
    }

    if (FAILED(client->GetBufferSize(&buffer_frames)) || buffer_frames == 0) {
      fail_open();
      return;
    }

    if (FAILED(client->GetService(kIidIAudioRenderClient,
                                  reinterpret_cast<void**>(&render_client))) ||
        render_client == nullptr) {
      fail_open();
      return;
    }

    REFERENCE_TIME stream_latency = 0;
    (void)client->GetStreamLatency(&stream_latency);
    const std::int64_t buffer_ns = static_cast<std::int64_t>(
        static_cast<long double>(buffer_frames) * 1'000'000'000.0L /
        static_cast<long double>(config_.sample_rate));
    const std::int64_t total_latency_ns =
        std::max<std::int64_t>(0, static_cast<std::int64_t>(stream_latency) * 100) + buffer_ns;
    latency_ns_.store(total_latency_ns, std::memory_order_release);

    {
      std::lock_guard<std::mutex> lock(mutex_);
      open_status_ = core::Status{};
      open_done_ = true;
    }
    cv_.notify_all();

    auto fill_available = [&](UINT32 frames_to_write, hal::AudioFillCallback cb, void* user) {
      if (frames_to_write == 0 || cb == nullptr) {
        return;
      }
      BYTE* raw = nullptr;
      if (SUCCEEDED(render_client->GetBuffer(frames_to_write, &raw)) && raw != nullptr) {
        const std::size_t sample_count =
            static_cast<std::size_t>(frames_to_write) * static_cast<std::size_t>(config_.channel_count);
        cb(user, std::span<float>(reinterpret_cast<float*>(raw), sample_count));
        render_client->ReleaseBuffer(frames_to_write, 0);
      }
    };

    bool active = false;
    hal::AudioFillCallback active_fill = nullptr;
    void* active_user = nullptr;

    for (;;) {
      // 处理挂起控制命令。
      Cmd cmd = Cmd::none;
      {
        std::lock_guard<std::mutex> lock(mutex_);
        if (quit_ || pending_cmd_ == Cmd::close) {
          break;
        }
        cmd = pending_cmd_;
        pending_cmd_ = Cmd::none;
        if (cmd == Cmd::start) {
          active_fill = fill_;
          active_user = user_;
        }
      }

      if (cmd == Cmd::start) {
        core::Status start_status{};
        if (!active) {
          (void)client->Reset();
          fill_available(buffer_frames, active_fill, active_user);
          if (FAILED(client->Start())) {
            start_status = core::ErrorCode::audio_failed;
          } else {
            active = true;
          }
        }
        {
          std::lock_guard<std::mutex> lock(mutex_);
          running_ = active;
          cmd_status_ = start_status;
          cmd_done_ = true;
        }
        cv_.notify_all();
      } else if (cmd == Cmd::stop) {
        if (active) {
          (void)client->Stop();
          (void)client->Reset();
          active = false;
        }
        {
          std::lock_guard<std::mutex> lock(mutex_);
          running_ = false;
          cmd_status_ = {};
          cmd_done_ = true;
        }
        cv_.notify_all();
      }

      if (!active) {
        WaitForSingleObject(control_event_, INFINITE);
        continue;
      }

      HANDLE handles[2] = {control_event_, audio_event};
      const DWORD waited = WaitForMultipleObjects(2, handles, FALSE, 100);
      if (waited == WAIT_OBJECT_0) {
        continue;  // 收到控制命令（stop / close）
      }
      if (waited == WAIT_OBJECT_0 + 1 || waited == WAIT_TIMEOUT) {
        UINT32 padding = 0;
        if (SUCCEEDED(client->GetCurrentPadding(&padding)) && padding < buffer_frames) {
          fill_available(buffer_frames - padding, active_fill, active_user);
        }
      }
    }

    cleanup();
  }

  hal::AudioOutputConfig config_{};
  std::atomic<std::int64_t> latency_ns_{0};
  HANDLE control_event_ = nullptr;
  std::thread thread_;

  std::mutex mutex_;
  std::condition_variable cv_;
  bool opened_ = false;
  bool running_ = false;
  bool quit_ = false;
  bool open_done_ = false;
  core::Status open_status_{};
  Cmd pending_cmd_ = Cmd::none;
  bool cmd_done_ = false;
  core::Status cmd_status_{};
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

}  // namespace mediaflow::platform::windows
