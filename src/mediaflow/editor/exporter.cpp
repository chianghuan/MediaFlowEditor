// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#include "mediaflow/editor/exporter.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "mediaflow/core/coroutine/detached.hpp"
#include "mediaflow/core/coroutine/sync_wait.hpp"
#include "mediaflow/core/platform/atomic_file.hpp"
#include "mediaflow/core/runtime/buffer_pool.hpp"
#include "mediaflow/core/runtime/epoch_source.hpp"
#include "mediaflow/core/runtime/frame_output.hpp"
#include "mediaflow/core/runtime/token_admission.hpp"
#include "mediaflow/core/runtime/token_pump.hpp"
#include "mediaflow/editor/editor_runtime.hpp"
#include "mediaflow/editor/player_graph.hpp"
#include "mediaflow/ffmpeg/audio_encoder.hpp"
#include "mediaflow/ffmpeg/muxer.hpp"
#include "mediaflow/ffmpeg/sample_converter.hpp"
#include "mediaflow/ffmpeg/soft_video_encoder.hpp"
#include "mediaflow/hal/renderer.hpp"

namespace mediaflow::editor {
namespace {

constexpr std::size_t kExportAdmissionCapacity = 4;
constexpr std::int64_t kAudioBlockFrames = 1024;
constexpr std::chrono::nanoseconds kAudioInterleaveLead = std::chrono::milliseconds(200);

std::uint32_t align_even(std::uint32_t value) noexcept {
  if (value <= 2) {
    return 2;
  }
  return value & ~1U;
}

std::uint32_t round_to_even(double value) noexcept {
  if (!(value >= 2.0)) {
    return 2;
  }
  const auto rounded = static_cast<std::uint64_t>(std::llround(value / 2.0)) * 2ULL;
  return static_cast<std::uint32_t>(std::max<std::uint64_t>(2ULL, rounded));
}

bool resolve_target_dimensions(const ExportVideoOptions& video, std::uint32_t canvas_w,
                               std::uint32_t canvas_h, std::uint32_t& out_w,
                               std::uint32_t& out_h) noexcept {
  if (canvas_w == 0 || canvas_h == 0) {
    return false;
  }
  if (video.width == 0 && video.height == 0) {
    out_w = align_even(canvas_w);
    out_h = align_even(canvas_h);
    return true;
  }
  if (video.width > 0 && video.height == 0) {
    if (video.width < 2 || (video.width & 1U) != 0U) {
      return false;
    }
    out_w = video.width;
    out_h = round_to_even(static_cast<double>(video.width) * static_cast<double>(canvas_h) /
                          static_cast<double>(canvas_w));
    return true;
  }
  if (video.width == 0 && video.height > 0) {
    if (video.height < 2 || (video.height & 1U) != 0U) {
      return false;
    }
    out_h = video.height;
    out_w = round_to_even(static_cast<double>(video.height) * static_cast<double>(canvas_w) /
                          static_cast<double>(canvas_h));
    return true;
  }
  if (video.width < 2 || video.height < 2 || (video.width & 1U) != 0U ||
      (video.height & 1U) != 0U) {
    return false;
  }
  out_w = video.width;
  out_h = video.height;
  return true;
}

struct ExportCpuTexture {
  hal::GpuTexture texture;
  std::vector<std::uint8_t> pixels;
};

core::BufferTraits cpu_texture_traits(std::uint32_t width, std::uint32_t height,
                                      hal::PixelFormat format, bool fill_black) {
  core::BufferTraits traits;
  traits.create = [width, height, format, fill_black]() -> void* {
    auto* tex = new ExportCpuTexture{};
    tex->pixels.resize(static_cast<std::size_t>(width) * height * 4, 0);
    if (fill_black) {
      auto* words = reinterpret_cast<std::uint32_t*>(tex->pixels.data());
      std::fill_n(words, static_cast<std::size_t>(width) * height, 0xFF000000U);
    }
    tex->texture.native_texture = tex->pixels.data();
    tex->texture.width = width;
    tex->texture.height = height;
    tex->texture.format = format;
    tex->texture.kind = hal::TextureKind::cpu_buffer;
    return tex;
  };
  traits.destroy = [](void* ptr) { delete static_cast<ExportCpuTexture*>(ptr); };
  return traits;
}

// 编码前一步双线性重采样（支持 FillMode::aspect_fit / aspect_fill / stretch）。
void resample_bgra_frame(const std::uint8_t* src, std::uint32_t src_w, std::uint32_t src_h,
                         std::uint8_t* dst, std::uint32_t dst_w, std::uint32_t dst_h,
                         FillMode fill_mode) noexcept {
  const PresentMapping m = compute_present_mapping(src_w, src_h, dst_w, dst_h, fill_mode);
  auto* dst_u32 = reinterpret_cast<std::uint32_t*>(dst);
  if (m.dst.x > 0 || m.dst.y > 0 || m.dst.width < dst_w || m.dst.height < dst_h) {
    std::fill_n(dst_u32, static_cast<std::size_t>(dst_w) * dst_h, 0xFF000000U);
  }
  if (m.src.width == 0 || m.src.height == 0 || m.dst.width == 0 || m.dst.height == 0) {
    return;
  }

  const double scale_x = static_cast<double>(m.src.width) / static_cast<double>(m.dst.width);
  const double scale_y = static_cast<double>(m.src.height) / static_cast<double>(m.dst.height);

  for (std::uint32_t dy = 0; dy < m.dst.height; ++dy) {
    const double sy_f =
        static_cast<double>(m.src.y) + (static_cast<double>(dy) + 0.5) * scale_y - 0.5;
    const double sy_clamped =
        std::clamp(sy_f, static_cast<double>(m.src.y),
                   static_cast<double>(m.src.y + m.src.height - 1));
    const auto sy0 = static_cast<std::uint32_t>(std::floor(sy_clamped));
    const std::uint32_t sy1 = std::min(sy0 + 1, m.src.y + m.src.height - 1);
    const double fy = sy_clamped - static_cast<double>(sy0);
    const auto wy1 = static_cast<std::uint32_t>(std::lround(fy * 256.0));
    const std::uint32_t wy0 = 256U - wy1;

    const std::uint8_t* row0 = src + static_cast<std::size_t>(sy0) * src_w * 4;
    const std::uint8_t* row1 = src + static_cast<std::size_t>(sy1) * src_w * 4;
    std::uint8_t* dst_row =
        dst + (static_cast<std::size_t>(m.dst.y + dy) * dst_w + m.dst.x) * 4;

    for (std::uint32_t dx = 0; dx < m.dst.width; ++dx) {
      const double sx_f =
          static_cast<double>(m.src.x) + (static_cast<double>(dx) + 0.5) * scale_x - 0.5;
      const double sx_clamped =
          std::clamp(sx_f, static_cast<double>(m.src.x),
                     static_cast<double>(m.src.x + m.src.width - 1));
      const auto sx0 = static_cast<std::uint32_t>(std::floor(sx_clamped));
      const std::uint32_t sx1 = std::min(sx0 + 1, m.src.x + m.src.width - 1);
      const double fx = sx_clamped - static_cast<double>(sx0);
      const auto wx1 = static_cast<std::uint32_t>(std::lround(fx * 256.0));
      const std::uint32_t wx0 = 256U - wx1;

      const std::uint8_t* p00 = row0 + static_cast<std::size_t>(sx0) * 4;
      const std::uint8_t* p01 = row0 + static_cast<std::size_t>(sx1) * 4;
      const std::uint8_t* p10 = row1 + static_cast<std::size_t>(sx0) * 4;
      const std::uint8_t* p11 = row1 + static_cast<std::size_t>(sx1) * 4;
      std::uint8_t* out = dst_row + static_cast<std::size_t>(dx) * 4;

      for (int c = 0; c < 4; ++c) {
        const std::uint32_t top = p00[c] * wx0 + p01[c] * wx1;
        const std::uint32_t bot = p10[c] * wx0 + p11[c] * wx1;
        out[c] = static_cast<std::uint8_t>((top * wy0 + bot * wy1 + 32768U) >> 16);
      }
    }
  }
}

std::filesystem::path make_staging_path(const std::filesystem::path& output_path) {
  static std::atomic<std::uint64_t> counter{0};
  const std::uint64_t seq = counter.fetch_add(1, std::memory_order_relaxed);
  std::filesystem::path staged = output_path;
  staged += ".mf_" + std::to_string(seq) + ".part";
  return staged;
}

using core::atomic_replace_file;

struct ExportTokenSignal {
  std::mutex mutex;
  std::condition_variable cv;
  std::size_t in_flight = 0;
  bool failed = false;
  core::Status failure_status{};
};

core::Task<void> run_export_video_token(std::shared_ptr<PlayerGraph> graph,
                                        std::shared_ptr<ExportTokenSignal> signal,
                                        core::VideoToken token,
                                        core::TokenAdmission::Slot slot) {
  const core::VideoResult result = co_await graph->video().flow().execute(token);
  slot.release();
  {
    std::lock_guard<std::mutex> lock(signal->mutex);
    if (result.status == core::StageStatus::failed && !signal->failed) {
      signal->failed = true;
      signal->failure_status = core::ErrorCode::encode_failed;
    }
    if (signal->in_flight > 0) {
      --signal->in_flight;
    }
  }
  signal->cv.notify_all();
  co_return;
}

}  // namespace

ExportSize resolve_export_size(ResolutionPreset preset, std::uint32_t canvas_width,
                               std::uint32_t canvas_height) noexcept {
  if (canvas_width == 0 || canvas_height == 0) {
    return ExportSize{0, 0};
  }
  std::uint32_t short_edge = 0;
  switch (preset) {
    case ResolutionPreset::match_canvas:
      return ExportSize{align_even(canvas_width), align_even(canvas_height)};
    case ResolutionPreset::p480:
      short_edge = 480;
      break;
    case ResolutionPreset::p720:
      short_edge = 720;
      break;
    case ResolutionPreset::p1080:
      short_edge = 1080;
      break;
    case ResolutionPreset::p1440_2k:
      short_edge = 1440;
      break;
    case ResolutionPreset::p2160_4k:
      short_edge = 2160;
      break;
  }
  if (canvas_width >= canvas_height) {
    const std::uint32_t w = round_to_even(static_cast<double>(short_edge) *
                                          static_cast<double>(canvas_width) /
                                          static_cast<double>(canvas_height));
    return ExportSize{w, short_edge};
  }
  const std::uint32_t h = round_to_even(static_cast<double>(short_edge) *
                                        static_cast<double>(canvas_height) /
                                        static_cast<double>(canvas_width));
  return ExportSize{short_edge, h};
}

class MediaFlowExporter::Impl {
 public:
  ~Impl() {
    static_cast<void>(cancel());
    join_worker();
  }

  void set_progress_callback(ProgressCallback callback) {
    std::lock_guard<std::mutex> lock(mutex_);
    progress_callback_ = std::move(callback);
  }

  bool active() const noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    return active_;
  }

  bool running() const noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    return snapshot_.state == ExportState::running;
  }

  ExportSnapshot snapshot() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return snapshot_;
  }

  core::Status activate(std::shared_ptr<EditorRuntime> runtime, std::shared_ptr<PlayerGraph> graph,
                        PlayerContent content, ExportConfig config, std::uint64_t epoch) {
    if (!runtime || !graph) {
      return core::ErrorCode::invalid_argument;
    }
    if (config.output_path.empty()) {
      return core::ErrorCode::invalid_argument;
    }
    if (!config.video.enabled && !config.audio.enabled) {
      return core::ErrorCode::invalid_argument;
    }
    if (config.video.enabled) {
      if (!config.video.fps.valid()) {
        return core::ErrorCode::invalid_argument;
      }
      std::uint32_t tw = 0;
      std::uint32_t th = 0;
      if (!resolve_target_dimensions(config.video, content.canvas_width, content.canvas_height, tw,
                                     th)) {
        return core::ErrorCode::invalid_argument;
      }
    }
    if (content.duration <= std::chrono::nanoseconds::zero()) {
      return core::ErrorCode::not_ready;
    }

    const std::chrono::nanoseconds in_ts =
        std::clamp(config.export_in, std::chrono::nanoseconds::zero(), content.duration);
    const std::chrono::nanoseconds out_ts =
        (config.export_out > std::chrono::nanoseconds::zero())
            ? std::clamp(config.export_out, in_ts, content.duration)
            : content.duration;
    if (out_ts <= in_ts) {
      return core::ErrorCode::invalid_argument;
    }

    join_worker();
    {
      std::lock_guard<std::mutex> lock(mutex_);
      if (snapshot_.state == ExportState::running) {
        return core::ErrorCode::invalid_argument;
      }
      runtime_ = std::move(runtime);
      graph_ = std::move(graph);
      content_ = std::move(content);
      config_ = std::move(config);
      export_in_ = in_ts;
      export_out_ = out_ts;
      epoch_ = epoch;
      active_ = true;
      cancel_requested_.store(false, std::memory_order_release);

      ExportSnapshot fresh;
      fresh.state = ExportState::idle;
      fresh.draft_duration = content_.duration;
      fresh.export_duration = out_ts - in_ts;
      fresh.exported_pts = in_ts;
      snapshot_ = std::move(fresh);
    }
    return {};
  }

  core::Status deactivate() {
    {
      std::lock_guard<std::mutex> lock(mutex_);
      if (snapshot_.state == ExportState::running) {
        return core::ErrorCode::invalid_argument;
      }
    }
    join_worker();
    std::shared_ptr<PlayerGraph> graph;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      active_ = false;
      graph = std::move(graph_);
      runtime_.reset();
    }
    if (graph) {
      graph->video().detach_sink();
      if (graph->audio() != nullptr) {
        graph->audio()->detach_sink();
      }
    }
    return {};
  }

  core::Status start(ProgressCallback on_progress) {
    {
      std::lock_guard<std::mutex> lock(mutex_);
      if (!active_) {
        return core::ErrorCode::not_ready;
      }
      if (snapshot_.state == ExportState::running) {
        return core::ErrorCode::invalid_argument;
      }
      if (on_progress) {
        progress_callback_ = std::move(on_progress);
      }
      cancel_requested_.store(false, std::memory_order_release);
      snapshot_.state = ExportState::running;
      snapshot_.committed_frames = 0;
      snapshot_.bytes_written = 0;
      snapshot_.exported_pts = export_in_;
      snapshot_.progress = 0.0;
      snapshot_.error = {};
    }
    join_worker();
    worker_ = std::thread([this] { run_export(); });
    return {};
  }

  core::Status cancel() {
    std::shared_ptr<PlayerGraph> graph;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      if (snapshot_.state != ExportState::running) {
        return {};
      }
      cancel_requested_.store(true, std::memory_order_release);
      graph = graph_;
    }
    epochs_.advance();
    if (graph) {
      graph->abort_in_flight(/*permanent=*/false);
    }
    return wait();
  }

  core::Status wait() {
    join_worker();
    std::lock_guard<std::mutex> lock(mutex_);
    if (snapshot_.state == ExportState::completed) {
      return {};
    }
    if (snapshot_.state == ExportState::cancelled) {
      return core::ErrorCode::cancelled;
    }
    if (!snapshot_.error.ok()) {
      return snapshot_.error;
    }
    return {};
  }

 private:
  void join_worker() {
    if (worker_.joinable() && worker_.get_id() != std::this_thread::get_id()) {
      worker_.join();
    }
  }

  void notify_progress(const ExportSnapshot& snap) {
    ProgressCallback cb;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      snapshot_ = snap;
      cb = progress_callback_;
    }
    if (cb) {
      cb(snap);
    }
  }

  void finish_with(ExportState state, core::Status error, std::uint64_t bytes_written = 0,
                   bool force_complete_progress = false) {
    ExportSnapshot snap;
    ProgressCallback cb;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      snapshot_.state = state;
      snapshot_.error = error;
      if (bytes_written > 0) {
        snapshot_.bytes_written = bytes_written;
      }
      if (force_complete_progress) {
        snapshot_.exported_pts = export_out_;
        snapshot_.progress = 1.0;
      }
      snap = snapshot_;
      cb = progress_callback_;
    }
    if (cb) {
      cb(snap);
    }
  }

  void run_export() {
    std::shared_ptr<EditorRuntime> runtime;
    std::shared_ptr<PlayerGraph> graph;
    PlayerContent content;
    ExportConfig config;
    std::chrono::nanoseconds export_in{0};
    std::chrono::nanoseconds export_out{0};
    std::uint64_t base_epoch = 1;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      runtime = runtime_;
      graph = graph_;
      content = content_;
      config = config_;
      export_in = export_in_;
      export_out = export_out_;
      base_epoch = epoch_;
    }

    const std::chrono::nanoseconds export_duration = export_out - export_in;
    const std::filesystem::path output_path(config.output_path);
    const std::filesystem::path staged_path = make_staging_path(output_path);
    if (output_path.has_parent_path()) {
      std::error_code ec;
      std::filesystem::create_directories(output_path.parent_path(), ec);
    }

    const std::uint64_t run_epoch = std::max<std::uint64_t>(base_epoch, epochs_.current() + 1);
    while (epochs_.current() < run_epoch) {
      epochs_.advance();
    }

    // 1. 解析目标输出尺寸并配置视频编码器（如启用视频）。
    const bool has_video = config.video.enabled;
    std::uint32_t target_w = 0;
    std::uint32_t target_h = 0;
    std::unique_ptr<ffmpeg::FFmpegSoftVideoEncoder> video_encoder;
    std::string active_video_backend;

    if (has_video) {
      if (!resolve_target_dimensions(config.video, content.canvas_width, content.canvas_height,
                                     target_w, target_h)) {
        finish_with(ExportState::failed, core::ErrorCode::invalid_argument);
        return;
      }
      video_encoder = std::make_unique<ffmpeg::FFmpegSoftVideoEncoder>();
      hal::VideoEncoderConfig enc_cfg;
      enc_cfg.selected_capabilities = video_encoder->query_capabilities();
      enc_cfg.codec = config.video.codec;
      enc_cfg.width = target_w;
      enc_cfg.height = target_h;
      enc_cfg.fps_numerator = config.video.fps.num;
      enc_cfg.fps_denominator = config.video.fps.den;
      enc_cfg.bitrate = config.video.rate_control.target_bitrate_bps;
      enc_cfg.max_bitrate = config.video.rate_control.max_bitrate_bps;
      enc_cfg.input_color = config.video.color;
      enc_cfg.profile = config.video.profile;
      enc_cfg.speed_preset = config.video.speed_preset;
      enc_cfg.rate_control = config.video.rate_control.mode;
      enc_cfg.quality_preset = config.video.rate_control.quality_preset;
      enc_cfg.quality = config.video.rate_control.quality;
      enc_cfg.keyframe_interval = config.video.keyframe_interval;
      enc_cfg.max_b_frames = config.video.max_b_frames;
      enc_cfg.closed_gop = config.video.closed_gop;

      const core::Status enc_status = video_encoder->configure(enc_cfg);
      if (!enc_status.ok()) {
        finish_with(ExportState::failed, enc_status);
        return;
      }
      active_video_backend = video_encoder->backend_name();
    }

    // 2. 配置音频编码器（当启用音频且草稿存在有效音轨时）。
    const bool has_audio =
        config.audio.enabled && graph->audio() != nullptr && graph->audio()->has_tracks();

    // 2a. 纯音频 WAV（PCM s16le / f32le）直写路径：支持任意采样率/声道（如 16kHz 单声道给 ASR）。
    if (!has_video && has_audio && config.container.format == "wav") {
      const bool use_f32 = (config.audio.codec == AudioExportCodec::pcm_f32le);
      const std::uint32_t out_rate =
          config.audio.sample_rate > 0 ? config.audio.sample_rate : 48000U;
      const std::uint32_t out_ch =
          config.audio.channel_count > 0 ? config.audio.channel_count : 2U;
      const std::uint16_t bits_per_sample = use_f32 ? 32U : 16U;
      const std::uint16_t audio_fmt_tag = use_f32 ? 3U : 1U;  // 3=IEEE_FLOAT, 1=PCM

      const core::AudioFormat afmt = graph->audio()->format();
      ffmpeg::SampleConverter converter;
      if (const core::Status conv_ok = converter.configure(
              ffmpeg::SampleFormat::f32_interleaved, afmt.sample_rate, afmt.channel_count,
              ffmpeg::SampleFormat::f32_interleaved, out_rate, out_ch);
          !conv_ok.ok()) {
        finish_with(ExportState::failed, conv_ok);
        return;
      }

      std::ofstream wav(staged_path, std::ios::binary | std::ios::trunc);
      if (!wav) {
        finish_with(ExportState::failed, core::ErrorCode::container_open_failed);
        return;
      }
      // 预留 44 字节 RIFF/WAV 头，写完后回填 chunk 长度。
      std::uint8_t wav_hdr[44]{};
      wav.write(reinterpret_cast<const char*>(wav_hdr), sizeof(wav_hdr));

      std::uint64_t data_bytes = 0;
      struct WavCommitter final : public core::IAudioCommitter {
        ffmpeg::SampleConverter& conv;
        std::ofstream& out;
        std::uint32_t out_channels;
        bool f32;
        std::uint64_t& written_bytes;
        std::vector<float> resampled;
        std::vector<std::int16_t> pcm16;

        WavCommitter(ffmpeg::SampleConverter& c, std::ofstream& o, std::uint32_t ch, bool is_f32,
                     std::uint64_t& wb)
            : conv(c), out(o), out_channels(ch), f32(is_f32), written_bytes(wb) {}

        core::Status commit(const core::AudioRequest&, std::span<const float> interleaved_pcm,
                            std::size_t frames) override {
          if (frames == 0 || interleaved_pcm.empty()) {
            return {};
          }
          const std::size_t max_out = std::max<std::size_t>(conv.max_output_frames(frames), 1U);
          resampled.resize(max_out * out_channels);
          core::Expected<std::size_t> got = conv.convert(interleaved_pcm, frames, resampled, max_out);
          if (!got) {
            return got.error();
          }
          const std::size_t total_samples = got.value() * out_channels;
          if (total_samples == 0) {
            return {};
          }
          if (f32) {
            const std::size_t bytes = total_samples * sizeof(float);
            out.write(reinterpret_cast<const char*>(resampled.data()),
                      static_cast<std::streamsize>(bytes));
            written_bytes += bytes;
          } else {
            pcm16.resize(total_samples);
            for (std::size_t i = 0; i < total_samples; ++i) {
              const float clamped = std::clamp(resampled[i], -1.0F, 1.0F);
              pcm16[i] = static_cast<std::int16_t>(std::lrint(clamped * 32767.0F));
            }
            const std::size_t bytes = total_samples * sizeof(std::int16_t);
            out.write(reinterpret_cast<const char*>(pcm16.data()),
                      static_cast<std::streamsize>(bytes));
            written_bytes += bytes;
          }
          return out.good() ? core::Status{} : core::Status(core::ErrorCode::container_write_failed);
        }
      };

      WavCommitter wav_committer(converter, wav, out_ch, use_f32, data_bytes);
      if (const core::Status attached = graph->audio()->attach_offline_sink(wav_committer);
          !attached.ok()) {
        wav.close();
        std::error_code ec;
        std::filesystem::remove(staged_path, ec);
        finish_with(ExportState::failed, attached);
        return;
      }
      if (const core::Status synced = graph->barrier().run(run_epoch, export_in); !synced.ok()) {
        graph->audio()->detach_sink();
        wav.close();
        std::error_code ec;
        std::filesystem::remove(staged_path, ec);
        finish_with(ExportState::failed, synced);
        return;
      }

      {
        ExportSnapshot init_snap = snapshot();
        notify_progress(init_snap);
      }

      const std::int64_t end_sample = core::time_to_sample(export_out, afmt.sample_rate);
      std::int64_t cur_sample = core::time_to_sample(export_in, afmt.sample_rate);
      core::Status wav_err{};
      while (cur_sample < end_sample) {
        if (cancel_requested_.load(std::memory_order_acquire)) {
          wav_err = core::ErrorCode::cancelled;
          break;
        }
        const std::int64_t count = std::min<std::int64_t>(kAudioBlockFrames, end_sample - cur_sample);
        core::AudioRequest req = graph->audio()->make_request(
            core::SampleRange{cur_sample, count}, run_epoch, epochs_.view(), 1.0, 1.0F, false);
        const core::AudioResult res = core::sync_wait(graph->audio()->flow().execute(req));
        if (res.status == core::StageStatus::cancelled) {
          wav_err = core::ErrorCode::cancelled;
          break;
        }
        if (res.status == core::StageStatus::failed) {
          wav_err = core::ErrorCode::audio_encode_failed;
          break;
        }
        cur_sample += count;
        ExportSnapshot snap = snapshot();
        snap.exported_pts = std::min(core::sample_to_time(cur_sample, afmt.sample_rate), export_out);
        if (export_duration.count() > 0) {
          snap.progress = std::clamp(static_cast<double>((snap.exported_pts - export_in).count()) /
                                         static_cast<double>(export_duration.count()),
                                     0.0, 0.99);
        }
        notify_progress(snap);
      }

      graph->audio()->detach_sink();
      if (wav_err.ok()) {
        const auto data_u32 = static_cast<std::uint32_t>(
            std::min<std::uint64_t>(data_bytes, 0xFFFFFFFFULL - 36ULL));
        const std::uint32_t riff_size = 36U + data_u32;
        const std::uint32_t fmt_size = 16U;
        const std::uint16_t ch_u16 = static_cast<std::uint16_t>(out_ch);
        const std::uint16_t block_align = static_cast<std::uint16_t>(out_ch * (bits_per_sample / 8U));
        const std::uint32_t byte_rate = out_rate * block_align;
        std::memcpy(wav_hdr + 0, "RIFF", 4);
        std::memcpy(wav_hdr + 4, &riff_size, 4);
        std::memcpy(wav_hdr + 8, "WAVE", 4);
        std::memcpy(wav_hdr + 12, "fmt ", 4);
        std::memcpy(wav_hdr + 16, &fmt_size, 4);
        std::memcpy(wav_hdr + 20, &audio_fmt_tag, 2);
        std::memcpy(wav_hdr + 22, &ch_u16, 2);
        std::memcpy(wav_hdr + 24, &out_rate, 4);
        std::memcpy(wav_hdr + 28, &byte_rate, 4);
        std::memcpy(wav_hdr + 32, &block_align, 2);
        std::memcpy(wav_hdr + 34, &bits_per_sample, 2);
        std::memcpy(wav_hdr + 36, "data", 4);
        std::memcpy(wav_hdr + 40, &data_u32, 4);
        wav.seekp(0, std::ios::beg);
        wav.write(reinterpret_cast<const char*>(wav_hdr), sizeof(wav_hdr));
        wav.flush();
        if (!wav.good()) {
          wav_err = core::ErrorCode::container_write_failed;
        }
      }
      wav.close();

      if (wav_err.ok() && !cancel_requested_.load(std::memory_order_acquire)) {
        const core::Status replaced = atomic_replace_file(staged_path, output_path);
        if (replaced.ok()) {
          std::error_code ec;
          const std::uint64_t final_bytes =
              static_cast<std::uint64_t>(std::filesystem::file_size(output_path, ec));
          finish_with(ExportState::completed, {}, final_bytes, /*force_complete_progress=*/true);
          return;
        }
        wav_err = replaced;
      }
      std::error_code ec;
      std::filesystem::remove(staged_path, ec);
      if (cancel_requested_.load(std::memory_order_acquire) ||
          wav_err.error() == core::ErrorCode::cancelled) {
        finish_with(ExportState::cancelled, core::ErrorCode::cancelled);
      } else {
        finish_with(ExportState::failed, wav_err);
      }
      return;
    }

    std::unique_ptr<ffmpeg::AudioEncoder> audio_encoder;
    hal::AudioStreamParams audio_stream_params{};
    if (has_audio) {
      audio_encoder = std::make_unique<ffmpeg::AudioEncoder>();
      ffmpeg::AudioEncoderConfig a_cfg;
      a_cfg.sample_rate = config.audio.sample_rate;
      a_cfg.channel_count = config.audio.channel_count;
      a_cfg.bitrate = config.audio.bitrate_bps;
      const core::Status a_status = audio_encoder->configure(a_cfg);
      if (!a_status.ok()) {
        finish_with(ExportState::failed, a_status);
        return;
      }
      core::Expected<hal::AudioStreamParams> params = audio_encoder->stream_params();
      if (!params) {
        finish_with(ExportState::failed, params.error());
        return;
      }
      audio_stream_params = params.value();
    }

    // 3. 装配封装器并打开同目录 .part 临时文件。
    std::vector<hal::StreamParams> streams;
    std::uint8_t video_stream_idx = 0;
    std::uint8_t audio_stream_idx = 0;
    if (has_video) {
      video_stream_idx = static_cast<std::uint8_t>(streams.size());
      hal::StreamParams vp;
      vp.kind = hal::StreamKind::video;
      vp.video = video_encoder->stream_params();
      streams.push_back(vp);
    }
    if (has_audio) {
      audio_stream_idx = static_cast<std::uint8_t>(streams.size());
      hal::StreamParams ap;
      ap.kind = hal::StreamKind::audio;
      ap.audio = audio_stream_params;
      streams.push_back(ap);
    }
    if (streams.empty()) {
      finish_with(ExportState::failed, core::ErrorCode::invalid_argument);
      return;
    }

    ffmpeg::MuxStage muxer;
    hal::MuxOptions mux_opts;
    mux_opts.interleave = true;
    mux_opts.fast_start = config.container.fast_start;
    mux_opts.metadata = config.container.metadata;
    if (const core::Status opened = muxer.open(staged_path.string(), config.container.format,
                                               streams, mux_opts);
        !opened.ok()) {
      std::error_code ec;
      std::filesystem::remove(staged_path, ec);
      finish_with(ExportState::failed, opened);
      return;
    }
    if (const core::Status header = muxer.write_header(); !header.ok()) {
      muxer.close();
      std::error_code ec;
      std::filesystem::remove(staged_path, ec);
      finish_with(ExportState::failed, header);
      return;
    }

    // 4. 经 FlowEpochBarrier 复位复用的解码器与 Reader 到 export_in，不重建硬解会话。
    if (const core::Status synced = graph->barrier().run(run_epoch, export_in); !synced.ok()) {
      muxer.close();
      std::error_code ec;
      std::filesystem::remove(staged_path, ec);
      finish_with(ExportState::failed, synced);
      return;
    }

    // 5. 准备编码前重采样缓冲池、CFR 黑底帧池与音视频提交器。
    std::mutex mux_mutex;
    std::atomic<std::int64_t> video_pts_ns{export_in.count()};
    std::atomic<std::uint64_t> committed_video_frames{0};

    core::FixedIntervalClock export_clock(config.video.fps);
    std::uint64_t total_frames = 0;
    if (has_video) {
      while (export_clock.timestamp(total_frames) < export_duration) {
        ++total_frames;
      }
      if (total_frames == 0) {
        total_frames = 1;
      }
    }

    {
      ExportSnapshot init_snap = snapshot();
      init_snap.total_frames = total_frames;
      init_snap.active_video_backend = active_video_backend;
      notify_progress(init_snap);
    }

    // 音频提交器（由 OfflineAudioSinkStage 回调）：交错 float32 -> AAC 编码 -> 串行写盘。
    struct AudioCommitter final : public core::IAudioCommitter {
      ffmpeg::AudioEncoder& encoder;
      ffmpeg::MuxStage& mux;
      std::mutex& mux_mtx;
      std::uint8_t stream_idx = 0;

      AudioCommitter(ffmpeg::AudioEncoder& enc, ffmpeg::MuxStage& m, std::mutex& mtx,
                     std::uint8_t idx)
          : encoder(enc), mux(m), mux_mtx(mtx), stream_idx(idx) {}

      core::Status commit(const core::AudioRequest& req, std::span<const float> interleaved_pcm,
                          std::size_t frames) override {
        if (frames == 0 || interleaved_pcm.empty()) {
          return {};
        }
        if (const core::Status st = encoder.submit(interleaved_pcm, frames, req.context);
            !st.ok()) {
          return st;
        }
        for (;;) {
          core::Expected<ffmpeg::EncodedPacket> pkt = encoder.next_packet(req.context);
          if (!pkt) {
            if (pkt.error() == core::ErrorCode::not_ready) {
              break;
            }
            return pkt.error();
          }
          pkt.value().stream_index = stream_idx;
          std::lock_guard<std::mutex> lock(mux_mtx);
          if (const core::Status written = mux.submit_packet(pkt.value()); !written.ok()) {
            return written;
          }
        }
        return {};
      }
    };

    std::unique_ptr<AudioCommitter> audio_committer;
    std::int64_t audio_next_sample = 0;
    std::int64_t audio_end_sample = 0;
    if (has_audio) {
      audio_committer =
          std::make_unique<AudioCommitter>(*audio_encoder, muxer, mux_mutex, audio_stream_idx);
      if (const core::Status attached = graph->audio()->attach_offline_sink(*audio_committer);
          !attached.ok()) {
        muxer.close();
        std::error_code ec;
        std::filesystem::remove(staged_path, ec);
        finish_with(ExportState::failed, attached);
        return;
      }
      const core::AudioFormat afmt = graph->audio()->format();
      audio_next_sample = core::time_to_sample(export_in, afmt.sample_rate);
      audio_end_sample = core::time_to_sample(export_out, afmt.sample_rate);
    }

    auto pump_audio_until = [&](std::chrono::nanoseconds target_ts,
                                bool flush_tail = false) -> core::Status {
      if (!has_audio) {
        return {};
      }
      const core::AudioFormat afmt = graph->audio()->format();
      const std::int64_t target_sample =
          flush_tail ? audio_end_sample
                     : std::min(audio_end_sample, core::time_to_sample(target_ts, afmt.sample_rate));
      while (audio_next_sample < target_sample) {
        if (cancel_requested_.load(std::memory_order_acquire)) {
          return core::ErrorCode::cancelled;
        }
        const std::int64_t remaining = target_sample - audio_next_sample;
        // AAC 编码器要求非末帧必须严格满 1024 样本；未到尾部冲刷前不提交不足一块的零头。
        if (!flush_tail && remaining < kAudioBlockFrames) {
          break;
        }
        const std::int64_t count = std::min<std::int64_t>(kAudioBlockFrames, remaining);
        core::AudioRequest req = graph->audio()->make_request(
            core::SampleRange{audio_next_sample, count}, run_epoch, epochs_.view(), 1.0, 1.0F,
            false);
        const core::AudioResult res = core::sync_wait(graph->audio()->flow().execute(req));
        if (res.status == core::StageStatus::cancelled) {
          return core::ErrorCode::cancelled;
        }
        if (res.status == core::StageStatus::failed) {
          return core::ErrorCode::audio_encode_failed;
        }
        audio_next_sample += count;
      }
      return {};
    };

    core::Status run_error{};

    if (has_video) {
      // 编码前重采样缓冲池与 CFR 黑底帧池。
      core::FrameBufferPool resample_pool(
          cpu_texture_traits(target_w, target_h, hal::PixelFormat::bgra8, false), 2);
      core::FrameBufferPool black_pool(
          cpu_texture_traits(content.canvas_width, content.canvas_height, hal::PixelFormat::bgra8,
                             true),
          2);

      struct VideoCommitter final : public core::IFrameCommitter {
        Impl& owner;
        ffmpeg::FFmpegSoftVideoEncoder& encoder;
        ffmpeg::MuxStage& mux;
        std::mutex& mux_mtx;
        core::FrameBufferPool& resample_pool;
        std::uint32_t target_w;
        std::uint32_t target_h;
        FillMode fill_mode;
        std::uint8_t stream_idx;
        std::chrono::nanoseconds export_in;
        std::chrono::nanoseconds export_duration;
        std::uint64_t total_frames;
        std::atomic<std::int64_t>& video_pts_ns;
        std::atomic<std::uint64_t>& committed_frames;

        VideoCommitter(Impl& o, ffmpeg::FFmpegSoftVideoEncoder& enc, ffmpeg::MuxStage& m,
                       std::mutex& mtx, core::FrameBufferPool& rp, std::uint32_t tw,
                       std::uint32_t th, FillMode fm, std::uint8_t idx,
                       std::chrono::nanoseconds in_ts, std::chrono::nanoseconds dur,
                       std::uint64_t total, std::atomic<std::int64_t>& vpts,
                       std::atomic<std::uint64_t>& cframes)
            : owner(o),
              encoder(enc),
              mux(m),
              mux_mtx(mtx),
              resample_pool(rp),
              target_w(tw),
              target_h(th),
              fill_mode(fm),
              stream_idx(idx),
              export_in(in_ts),
              export_duration(dur),
              total_frames(total),
              video_pts_ns(vpts),
              committed_frames(cframes) {}

        core::Status commit(const core::VideoToken& token, const core::FrameRef& frame) override {
          if (owner.cancel_requested_.load(std::memory_order_acquire)) {
            return core::ErrorCode::cancelled;
          }
          const auto* src_tex = frame.as<hal::GpuTexture>();
          if (src_tex == nullptr || src_tex->native_texture == nullptr) {
            return core::ErrorCode::invalid_argument;
          }

          core::FrameRef to_encode = frame;
          if (src_tex->width != target_w || src_tex->height != target_h) {
            core::BufferHandle handle = resample_pool.acquire();
            if (!handle.valid()) {
              return core::ErrorCode::encode_failed;
            }
            auto* dst_tex = handle.as<ExportCpuTexture>();
            dst_tex->texture.format = src_tex->format;
            resample_bgra_frame(static_cast<const std::uint8_t*>(src_tex->native_texture),
                                src_tex->width, src_tex->height, dst_tex->pixels.data(), target_w,
                                target_h, fill_mode);
            to_encode = core::FrameRef(std::move(handle));
          }

          const std::chrono::nanoseconds rel_pts =
              std::max(std::chrono::nanoseconds::zero(), token.timeline_ts - export_in);
          if (const core::Status sub = encoder.submit_frame(to_encode, rel_pts); !sub.ok()) {
            return sub;
          }
          for (;;) {
            core::Expected<hal::EncodedPacket> pkt = core::sync_wait(encoder.retrieve_packet());
            if (!pkt) {
              if (pkt.error() == core::ErrorCode::not_ready) {
                break;
              }
              return pkt.error();
            }
            pkt.value().stream_index = stream_idx;
            std::lock_guard<std::mutex> lock(mux_mtx);
            if (const core::Status written = mux.submit_packet(pkt.value()); !written.ok()) {
              return written;
            }
          }

          const std::uint64_t done_frames =
              committed_frames.fetch_add(1, std::memory_order_acq_rel) + 1;
          video_pts_ns.store(token.timeline_ts.count(), std::memory_order_release);

          ExportSnapshot snap = owner.snapshot();
          snap.committed_frames = done_frames;
          snap.exported_pts = token.timeline_ts;
          if (export_duration.count() > 0) {
            const double ratio = static_cast<double>(rel_pts.count()) /
                                 static_cast<double>(export_duration.count());
            // 编码期间封顶 0.99，确保 1.0 仅在 flush + write_trailer + 原子重命名成功后发出。
            snap.progress = std::clamp(ratio, 0.0, 0.99);
          }
          owner.notify_progress(snap);
          return {};
        }
      };

      VideoCommitter video_committer(*this, *video_encoder, muxer, mux_mutex, resample_pool,
                                     target_w, target_h, config.video.fill_mode, video_stream_idx,
                                     export_in, export_duration, total_frames, video_pts_ns,
                                     committed_video_frames);

      auto transparent_factory = [&black_pool]() -> core::FrameRef {
        core::BufferHandle handle = black_pool.acquire();
        return handle.valid() ? core::FrameRef(std::move(handle)) : core::FrameRef{};
      };

      if (const core::Status attached =
              graph->video().attach_export_sink(video_committer, transparent_factory);
          !attached.ok()) {
        muxer.close();
        std::error_code ec;
        std::filesystem::remove(staged_path, ec);
        finish_with(ExportState::failed, attached);
        return;
      }

      // 空槽全速背压驱动：4 槽并发流水解码/合成，ExportSinkStage 按 TokenId 保序送编码器。
      core::TokenAdmission admission(kExportAdmissionCapacity);
      auto signal = std::make_shared<ExportTokenSignal>();

      std::uint64_t issued = 0;
      while (issued < total_frames) {
        if (cancel_requested_.load(std::memory_order_acquire)) {
          run_error = core::ErrorCode::cancelled;
          break;
        }
        {
          std::lock_guard<std::mutex> lock(signal->mutex);
          if (signal->failed) {
            run_error = signal->failure_status;
            break;
          }
        }

        // 协同步进音频，使音频交错水位始终领先视频 <= 200ms，防封装缓冲暴涨。
        const auto cur_vpts =
            std::chrono::nanoseconds{video_pts_ns.load(std::memory_order_acquire)};
        if (const core::Status a_st =
                pump_audio_until(std::min(export_out, cur_vpts + kAudioInterleaveLead));
            !a_st.ok()) {
          run_error = a_st;
          break;
        }

        core::VideoToken token;
        token.context.id = issued;
        token.context.epoch = run_epoch;
        token.context.speed = 1.0;
        token.context.output_kind = core::OutputKind::export_;
        token.context.cancel = epochs_.view();
        token.context.clock = nullptr;
        token.context.late_drop_threshold = std::chrono::nanoseconds::zero();
        token.timeline_ts = export_in + export_clock.timestamp(issued);
        token.clip_plan = true;
        token.clips = core::resolve_clip_requests(content.timeline, token.timeline_ts);
        for (const core::ClipRequest& req : token.clips) {
          if (std::find(token.active_tracks.begin(), token.active_tracks.end(), req.track) ==
              token.active_tracks.end()) {
            token.active_tracks.push_back(req.track);
          }
        }

        core::Expected<core::TokenAdmission::Slot> acquired = admission.try_acquire(token);
        if (!acquired) {
          std::unique_lock<std::mutex> lock(signal->mutex);
          signal->cv.wait_for(lock, std::chrono::milliseconds(5), [&] {
            return admission.available() > 0 || signal->failed ||
                   cancel_requested_.load(std::memory_order_acquire);
          });
          continue;
        }
        ++issued;

        {
          std::lock_guard<std::mutex> lock(signal->mutex);
          ++signal->in_flight;
        }
        core::dispatch_on(
            runtime->token,
            run_export_video_token(graph, signal, std::move(token), std::move(acquired).value()));
      }

      // 等待全部在途视频 Token 彻底排空（安全释放对 committer / encoder / pool 的引用）。
      if (!run_error.ok()) {
        epochs_.advance();
        graph->abort_in_flight(/*permanent=*/false);
      }
      {
        std::unique_lock<std::mutex> lock(signal->mutex);
        signal->cv.wait(lock, [&] { return signal->in_flight == 0; });
        if (run_error.ok() && signal->failed) {
          run_error = signal->failure_status;
        }
      }
    } else if (has_audio) {
      // 纯音频导出路径：顺序拉取整段音频并持续上报进度。
      const core::AudioFormat afmt = graph->audio()->format();
      while (audio_next_sample < audio_end_sample) {
        if (cancel_requested_.load(std::memory_order_acquire)) {
          run_error = core::ErrorCode::cancelled;
          break;
        }
        const std::int64_t count =
            std::min<std::int64_t>(kAudioBlockFrames, audio_end_sample - audio_next_sample);
        core::AudioRequest req = graph->audio()->make_request(
            core::SampleRange{audio_next_sample, count}, run_epoch, epochs_.view(), 1.0, 1.0F,
            false);
        const core::AudioResult res = core::sync_wait(graph->audio()->flow().execute(req));
        if (res.status == core::StageStatus::cancelled) {
          run_error = core::ErrorCode::cancelled;
          break;
        }
        if (res.status == core::StageStatus::failed) {
          run_error = core::ErrorCode::audio_encode_failed;
          break;
        }
        audio_next_sample += count;
        const std::chrono::nanoseconds cur_ts =
            core::sample_to_time(audio_next_sample, afmt.sample_rate);
        ExportSnapshot snap = snapshot();
        snap.exported_pts = std::min(cur_ts, export_out);
        if (export_duration.count() > 0) {
          snap.progress = std::clamp(static_cast<double>((snap.exported_pts - export_in).count()) /
                                         static_cast<double>(export_duration.count()),
                                     0.0, 0.99);
        }
        notify_progress(snap);
      }
    }

    // 6. 尾部排空：补齐剩余音频 -> 视频/音频编码器 flush -> write_trailer -> close -> 原子重命名。
    if (run_error.ok() && has_audio) {
      run_error = pump_audio_until(export_out, /*flush_tail=*/true);
    }

    if (run_error.ok() && has_video) {
      if (const core::Status fl = video_encoder->flush(); !fl.ok()) {
        run_error = fl;
      } else {
        for (;;) {
          core::Expected<hal::EncodedPacket> pkt =
              core::sync_wait(video_encoder->retrieve_packet());
          if (!pkt) {
            if (pkt.error() == core::ErrorCode::container_eof ||
                pkt.error() == core::ErrorCode::not_ready) {
              break;
            }
            run_error = pkt.error();
            break;
          }
          pkt.value().stream_index = video_stream_idx;
          if (const core::Status written = muxer.submit_packet(pkt.value()); !written.ok()) {
            run_error = written;
            break;
          }
        }
      }
    }

    if (run_error.ok() && has_audio) {
      if (const core::Status fl = audio_encoder->flush(); !fl.ok()) {
        run_error = fl;
      } else {
        for (;;) {
          core::Expected<ffmpeg::EncodedPacket> pkt = audio_encoder->next_packet();
          if (!pkt) {
            if (pkt.error() == core::ErrorCode::container_eof ||
                pkt.error() == core::ErrorCode::not_ready) {
              break;
            }
            run_error = pkt.error();
            break;
          }
          pkt.value().stream_index = audio_stream_idx;
          if (const core::Status written = muxer.submit_packet(pkt.value()); !written.ok()) {
            run_error = written;
            break;
          }
        }
      }
    }

    // 卸下导出 Sink（保留底层热解码器与 Reader），销毁编码器前先完成封装收尾。
    graph->video().detach_sink();
    if (graph->audio() != nullptr) {
      graph->audio()->detach_sink();
    }

    if (run_error.ok()) {
      run_error = muxer.write_trailer();
    }
    // 严格先 close 释放文件句柄再重命名/清理，防止 Windows ERROR_SHARING_VIOLATION。
    muxer.close();
    video_encoder.reset();
    audio_encoder.reset();

    if (run_error.ok() && !cancel_requested_.load(std::memory_order_acquire)) {
      const core::Status replaced = atomic_replace_file(staged_path, output_path);
      if (replaced.ok()) {
        std::error_code ec;
        const std::uint64_t final_bytes =
            static_cast<std::uint64_t>(std::filesystem::file_size(output_path, ec));
        finish_with(ExportState::completed, {}, final_bytes, /*force_complete_progress=*/true);
        return;
      }
      run_error = replaced;
    }

    // 取消或失败回滚：彻底删除 .part 临时文件，绝不污染原目标路径。
    std::error_code ec;
    std::filesystem::remove(staged_path, ec);
    const ExportState final_state =
        (run_error.error() == core::ErrorCode::cancelled ||
         cancel_requested_.load(std::memory_order_acquire))
            ? ExportState::cancelled
            : ExportState::failed;
    finish_with(final_state, final_state == ExportState::cancelled ? core::ErrorCode::cancelled
                                                                   : run_error);
  }

  mutable std::mutex mutex_;
  std::shared_ptr<EditorRuntime> runtime_;
  std::shared_ptr<PlayerGraph> graph_;
  PlayerContent content_;
  ExportConfig config_;
  std::chrono::nanoseconds export_in_{0};
  std::chrono::nanoseconds export_out_{0};
  std::uint64_t epoch_ = 1;
  bool active_ = false;
  core::EpochSource epochs_{1};
  std::atomic<bool> cancel_requested_{false};
  ExportSnapshot snapshot_{};
  ProgressCallback progress_callback_;
  std::thread worker_;
};

MediaFlowExporter::MediaFlowExporter() : impl_(std::make_unique<Impl>()) {}

MediaFlowExporter::~MediaFlowExporter() = default;

void MediaFlowExporter::set_progress_callback(ProgressCallback callback) {
  impl_->set_progress_callback(std::move(callback));
}

core::Status MediaFlowExporter::start(ProgressCallback on_progress) {
  return impl_->start(std::move(on_progress));
}

core::Status MediaFlowExporter::cancel() { return impl_->cancel(); }

core::Status MediaFlowExporter::wait() { return impl_->wait(); }

ExportSnapshot MediaFlowExporter::snapshot() const { return impl_->snapshot(); }

bool MediaFlowExporter::active() const noexcept { return impl_->active(); }

bool MediaFlowExporter::running() const noexcept { return impl_->running(); }

core::Status MediaFlowExporter::activate(std::shared_ptr<EditorRuntime> runtime,
                                         std::shared_ptr<PlayerGraph> graph, PlayerContent content,
                                         ExportConfig config, std::uint64_t epoch) {
  return impl_->activate(std::move(runtime), std::move(graph), std::move(content),
                         std::move(config), epoch);
}

core::Status MediaFlowExporter::deactivate() { return impl_->deactivate(); }

}  // namespace mediaflow::editor
