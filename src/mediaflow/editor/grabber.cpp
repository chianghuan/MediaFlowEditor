// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#include "mediaflow/editor/grabber.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <mutex>
#include <numeric>
#include <string>
#include <utility>
#include <vector>

#include "mediaflow/core/coroutine/sync_wait.hpp"
#include "mediaflow/core/runtime/buffer_pool.hpp"
#include "mediaflow/core/runtime/epoch_source.hpp"
#include "mediaflow/core/runtime/frame_output.hpp"
#include "mediaflow/core/runtime/video_token.hpp"
#include "mediaflow/editor/editor_runtime.hpp"
#include "mediaflow/editor/player_graph.hpp"
#include "mediaflow/ffmpeg/soft_image_encoder.hpp"
#include "mediaflow/hal/renderer.hpp"

namespace mediaflow::editor {

namespace {

using core::ErrorCode;
using core::Expected;
using core::Status;

std::uint32_t align_even_min2(std::uint32_t value) noexcept {
  if (value <= 2U) {
    return 2U;
  }
  return value & ~1U;
}

std::uint32_t round_to_even_min2(double value) noexcept {
  if (!(value >= 2.0)) {
    return 2U;
  }
  const auto rounded = static_cast<std::uint64_t>(std::llround(value / 2.0)) * 2ULL;
  return static_cast<std::uint32_t>(std::max<std::uint64_t>(2ULL, rounded));
}

struct GrabCpuTexture {
  hal::GpuTexture texture;
  std::vector<std::uint8_t> pixels;
};

core::BufferTraits black_texture_traits(std::uint32_t width, std::uint32_t height) {
  core::BufferTraits traits;
  traits.create = [width, height]() -> void* {
    auto* tex = new GrabCpuTexture{};
    tex->pixels.resize(static_cast<std::size_t>(width) * height * 4U, 0);
    auto* words = reinterpret_cast<std::uint32_t*>(tex->pixels.data());
    std::fill_n(words, static_cast<std::size_t>(width) * height, 0xFF000000U);
    tex->texture.native_texture = tex->pixels.data();
    tex->texture.width = width;
    tex->texture.height = height;
    tex->texture.format = hal::PixelFormat::bgra8;
    tex->texture.kind = hal::TextureKind::cpu_buffer;
    return tex;
  };
  traits.destroy = [](void* ptr) { delete static_cast<GrabCpuTexture*>(ptr); };
  return traits;
}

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
    const double sy = static_cast<double>(m.src.y) + (static_cast<double>(dy) + 0.5) * scale_y - 0.5;
    const double clamped_y = std::clamp(sy, 0.0, static_cast<double>(src_h - 1U));
    const auto y0 = static_cast<std::uint32_t>(std::floor(clamped_y));
    const std::uint32_t y1 = std::min(y0 + 1U, src_h - 1U);
    const double fy = clamped_y - static_cast<double>(y0);

    const std::uint8_t* row0 = src + static_cast<std::size_t>(y0) * src_w * 4U;
    const std::uint8_t* row1 = src + static_cast<std::size_t>(y1) * src_w * 4U;
    std::uint8_t* out_row =
        dst + (static_cast<std::size_t>(m.dst.y + dy) * dst_w + m.dst.x) * 4U;

    for (std::uint32_t dx = 0; dx < m.dst.width; ++dx) {
      const double sx =
          static_cast<double>(m.src.x) + (static_cast<double>(dx) + 0.5) * scale_x - 0.5;
      const double clamped_x = std::clamp(sx, 0.0, static_cast<double>(src_w - 1U));
      const auto x0 = static_cast<std::uint32_t>(std::floor(clamped_x));
      const std::uint32_t x1 = std::min(x0 + 1U, src_w - 1U);
      const double fx = clamped_x - static_cast<double>(x0);

      const std::uint8_t* p00 = row0 + x0 * 4U;
      const std::uint8_t* p10 = row0 + x1 * 4U;
      const std::uint8_t* p01 = row1 + x0 * 4U;
      const std::uint8_t* p11 = row1 + x1 * 4U;

      const double w00 = (1.0 - fx) * (1.0 - fy);
      const double w10 = fx * (1.0 - fy);
      const double w01 = (1.0 - fx) * fy;
      const double w11 = fx * fy;

      std::uint8_t* out_px = out_row + dx * 4U;
      for (int c = 0; c < 4; ++c) {
        const double val = p00[c] * w00 + p10[c] * w10 + p01[c] * w01 + p11[c] * w11;
        out_px[c] = static_cast<std::uint8_t>(std::clamp<int>(static_cast<int>(std::lround(val)),
                                                              0, 255));
      }
    }
  }
}

// 极简 5×7 点阵字模（0-9、':'、'.'），用于网格拼图左上角时间码，零字体库依赖。
const std::array<std::uint8_t, 7>* glyph_5x7(char ch) noexcept {
  static constexpr std::array<std::array<std::uint8_t, 7>, 12> kGlyphs = {{
      {0x0E, 0x11, 0x13, 0x15, 0x19, 0x11, 0x0E},  // 0
      {0x04, 0x0C, 0x04, 0x04, 0x04, 0x04, 0x0E},  // 1
      {0x0E, 0x11, 0x01, 0x06, 0x08, 0x10, 0x1F},  // 2
      {0x1F, 0x02, 0x04, 0x06, 0x01, 0x11, 0x0E},  // 3
      {0x02, 0x06, 0x0A, 0x12, 0x1F, 0x02, 0x02},  // 4
      {0x1F, 0x10, 0x1E, 0x01, 0x01, 0x11, 0x0E},  // 5
      {0x06, 0x08, 0x10, 0x1E, 0x11, 0x11, 0x0E},  // 6
      {0x1F, 0x01, 0x02, 0x04, 0x08, 0x08, 0x08},  // 7
      {0x0E, 0x11, 0x11, 0x0E, 0x11, 0x11, 0x0E},  // 8
      {0x0E, 0x11, 0x11, 0x0F, 0x01, 0x02, 0x0C},  // 9
      {0x00, 0x04, 0x04, 0x00, 0x04, 0x04, 0x00},  // :
      {0x00, 0x00, 0x00, 0x00, 0x00, 0x0C, 0x0C},  // .
  }};
  if (ch >= '0' && ch <= '9') return &kGlyphs[static_cast<std::size_t>(ch - '0')];
  if (ch == ':') return &kGlyphs[10];
  if (ch == '.') return &kGlyphs[11];
  return nullptr;
}

std::string format_short_timecode(std::chrono::nanoseconds ts) {
  const auto total_ms = std::max<std::int64_t>(
      0, std::chrono::duration_cast<std::chrono::milliseconds>(ts).count());
  const std::int64_t minutes = total_ms / 60'000;
  const std::int64_t seconds = (total_ms / 1'000) % 60;
  const std::int64_t tenths = (total_ms % 1'000) / 100;
  char buf[32];
  std::snprintf(buf, sizeof(buf), "%02lld:%02lld.%lld", static_cast<long long>(minutes),
                static_cast<long long>(seconds), static_cast<long long>(tenths));
  return std::string(buf);
}

void draw_timecode_badge(std::uint8_t* canvas, std::uint32_t canvas_w, std::uint32_t canvas_h,
                         std::uint32_t origin_x, std::uint32_t origin_y, std::uint32_t max_w,
                         std::uint32_t max_h, std::string_view text) noexcept {
  constexpr std::uint32_t kScale = 2U;
  constexpr std::uint32_t kCharW = 6U * kScale;
  constexpr std::uint32_t kCharH = 7U * kScale;
  constexpr std::uint32_t kPad = 4U;

  const std::uint32_t box_w =
      std::min(max_w, static_cast<std::uint32_t>(text.size()) * kCharW + kPad * 2U);
  const std::uint32_t box_h = std::min(max_h, kCharH + kPad * 2U);
  // 半透明黑底条
  for (std::uint32_t y = 0; y < box_h && origin_y + y < canvas_h; ++y) {
    std::uint8_t* row =
        canvas + (static_cast<std::size_t>(origin_y + y) * canvas_w + origin_x) * 4U;
    for (std::uint32_t x = 0; x < box_w && origin_x + x < canvas_w; ++x) {
      std::uint8_t* px = row + x * 4U;
      px[0] = static_cast<std::uint8_t>((px[0] * 80U) / 255U);
      px[1] = static_cast<std::uint8_t>((px[1] * 80U) / 255U);
      px[2] = static_cast<std::uint8_t>((px[2] * 80U) / 255U);
      px[3] = 255U;
    }
  }
  // 白色点阵字符
  for (std::size_t idx = 0; idx < text.size(); ++idx) {
    const auto* bits = glyph_5x7(text[idx]);
    if (bits == nullptr) {
      continue;
    }
    const std::uint32_t gx = origin_x + kPad + static_cast<std::uint32_t>(idx) * kCharW;
    const std::uint32_t gy = origin_y + kPad;
    for (std::uint32_t r = 0; r < 7U; ++r) {
      const std::uint8_t row_bits = (*bits)[r];
      for (std::uint32_t c = 0; c < 5U; ++c) {
        if ((row_bits & (1U << (4U - c))) == 0U) {
          continue;
        }
        for (std::uint32_t sy = 0; sy < kScale; ++sy) {
          const std::uint32_t py = gy + r * kScale + sy;
          if (py >= canvas_h || py >= origin_y + box_h) continue;
          for (std::uint32_t sx = 0; sx < kScale; ++sx) {
            const std::uint32_t px_x = gx + c * kScale + sx;
            if (px_x >= canvas_w || px_x >= origin_x + box_w) continue;
            std::uint8_t* px =
                canvas + (static_cast<std::size_t>(py) * canvas_w + px_x) * 4U;
            px[0] = 255U;
            px[1] = 255U;
            px[2] = 255U;
            px[3] = 255U;
          }
        }
      }
    }
  }
}

std::string format_extension(hal::ImageEncodeFormat fmt) {
  switch (fmt) {
    case hal::ImageEncodeFormat::png:
      return ".png";
    case hal::ImageEncodeFormat::jpeg:
      return ".jpg";
    case hal::ImageEncodeFormat::bmp:
      return ".bmp";
    case hal::ImageEncodeFormat::yuv420p:
      return ".yuv";
  }
  return ".png";
}

std::unique_ptr<hal::IImageEncoder> create_image_encoder(const core::BackendRegistry& registry,
                                                         std::string_view preferred) {
  auto try_create = [&](std::string_view name) -> std::unique_ptr<hal::IImageEncoder> {
    if (name.empty()) {
      return nullptr;
    }
    Expected<std::unique_ptr<core::Backend>> created =
        registry.create(core::BackendKind::image_encoder, name);
    if (!created || !created.value()) {
      return nullptr;
    }
    auto* raw = dynamic_cast<hal::IImageEncoder*>(created.value().get());
    if (raw == nullptr) {
      return nullptr;
    }
    created.value().release();
    return std::unique_ptr<hal::IImageEncoder>(raw);
  };

  if (!preferred.empty()) {
    if (auto enc = try_create(preferred)) {
      return enc;
    }
  }
  for (const core::BackendInfo& info : registry.available(core::BackendKind::image_encoder)) {
    if (auto enc = try_create(info.name)) {
      return enc;
    }
  }
  return std::make_unique<ffmpeg::FFmpegSoftImageEncoder>();
}

}  // namespace

GrabSize resolve_grab_size(std::uint32_t req_width, std::uint32_t req_height,
                           std::uint32_t canvas_width, std::uint32_t canvas_height,
                           bool align_even) noexcept {
  if (canvas_width == 0 || canvas_height == 0) {
    return GrabSize{0, 0};
  }
  std::uint32_t w = 0;
  std::uint32_t h = 0;
  if (req_width == 0 && req_height == 0) {
    w = canvas_width;
    h = canvas_height;
  } else if (req_width > 0 && req_height == 0) {
    w = req_width;
    const double scaled = static_cast<double>(req_width) * static_cast<double>(canvas_height) /
                          static_cast<double>(canvas_width);
    h = align_even ? round_to_even_min2(scaled)
                   : static_cast<std::uint32_t>(std::max<std::int64_t>(1, std::llround(scaled)));
  } else if (req_width == 0 && req_height > 0) {
    h = req_height;
    const double scaled = static_cast<double>(req_height) * static_cast<double>(canvas_width) /
                          static_cast<double>(canvas_height);
    w = align_even ? round_to_even_min2(scaled)
                   : static_cast<std::uint32_t>(std::max<std::int64_t>(1, std::llround(scaled)));
  } else {
    w = req_width;
    h = req_height;
  }
  if (align_even) {
    w = align_even_min2(w);
    h = align_even_min2(h);
  }
  return GrabSize{w, h};
}

class MediaFlowGrabber::Impl {
 public:
  struct CaptureCommitter final : public core::IFrameCommitter {
    core::FrameRef captured;
    core::Status commit(const core::VideoToken& /*token*/, const core::FrameRef& frame) override {
      captured = frame;
      return {};
    }
  };

  bool active() const noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    return active_;
  }

  Status activate(std::shared_ptr<EditorRuntime> runtime, std::shared_ptr<PlayerGraph> graph,
                  PlayerContent content, GrabberConfig config, std::uint64_t epoch) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!runtime || !graph || content.canvas_width == 0 || content.canvas_height == 0) {
      return ErrorCode::invalid_argument;
    }

    encoder_ = create_image_encoder(runtime->backends, config.preferred_image_encoder);
    if (!encoder_) {
      return ErrorCode::not_ready;
    }

    black_pool_ = std::make_unique<core::FrameBufferPool>(
        black_texture_traits(content.canvas_width, content.canvas_height), 2);
    committer_.captured.reset();

    core::FrameBufferPool* pool_ptr = black_pool_.get();
    const Status attached = graph->video().attach_export_sink(
        committer_, [pool_ptr]() -> core::FrameRef {
          return core::FrameRef(pool_ptr->acquire());
        });
    if (!attached.ok()) {
      black_pool_.reset();
      encoder_.reset();
      return attached;
    }

    runtime_ = std::move(runtime);
    graph_ = std::move(graph);
    content_ = std::move(content);
    config_ = std::move(config);
    current_epoch_ = epoch > 0 ? epoch : 1;
    epochs_.advance();
    next_token_id_ = 1;
    has_grabbed_ = false;
    last_pts_ = std::chrono::nanoseconds::zero();
    active_ = true;
    return {};
  }

  void update_content(PlayerContent content) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!active_) {
      return;
    }
    const bool canvas_changed =
        (content.canvas_width != content_.canvas_width ||
         content.canvas_height != content_.canvas_height);
    content_ = std::move(content);
    has_grabbed_ = false;
    if (canvas_changed && graph_) {
      graph_->video().detach_sink();
      black_pool_ = std::make_unique<core::FrameBufferPool>(
          black_texture_traits(content_.canvas_width, content_.canvas_height), 2);
      core::FrameBufferPool* pool_ptr = black_pool_.get();
      static_cast<void>(graph_->video().attach_export_sink(
          committer_, [pool_ptr]() -> core::FrameRef {
            return core::FrameRef(pool_ptr->acquire());
          }));
    }
  }

  Status deactivate() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!active_) {
      return {};
    }
    if (graph_) {
      graph_->video().detach_sink();
    }
    committer_.captured.reset();
    black_pool_.reset();
    encoder_.reset();
    graph_.reset();
    runtime_.reset();
    has_grabbed_ = false;
    active_ = false;
    return {};
  }

  Expected<GrabbedFrame> grab_locked(std::chrono::nanoseconds pts, const GrabOptions& options) {
    if (!active_ || !graph_ || !runtime_) {
      return ErrorCode::not_ready;
    }
    if (pts < std::chrono::nanoseconds::zero()) {
      return ErrorCode::invalid_argument;
    }

    const GrabSize target_size = resolve_grab_size(
        options.width, options.height, content_.canvas_width, content_.canvas_height,
        options.align_even);
    if (target_size.width == 0 || target_size.height == 0) {
      return ErrorCode::invalid_argument;
    }

    // 非顺序（首次、回跳或大跨度跳转）时推进代次并定位视频源；
    // 短距离递增抓取复用热解码会话，避免同 GOP 内重复 seek。
    constexpr std::chrono::seconds kForwardSeekThreshold{2};
    const bool need_seek =
        !has_grabbed_ || pts <= last_pts_ || (pts - last_pts_) > kForwardSeekThreshold;
    if (need_seek) {
      current_epoch_ = epochs_.advance();
      graph_->video().quiesce(current_epoch_, pts);
      if (const Status positioned = graph_->video().position_sources(current_epoch_, pts);
          !positioned.ok()) {
        return positioned.error();
      }
      if (const Status reset = graph_->video().reset_local(current_epoch_, pts); !reset.ok()) {
        return reset.error();
      }
      graph_->video().resume(current_epoch_);
    }

    const core::TokenId token_id = next_token_id_++;
    if (auto* sink = graph_->video().export_sink(); sink != nullptr) {
      sink->resume(token_id, std::chrono::nanoseconds::zero(), false);
    }

    committer_.captured.reset();
    core::VideoToken token;
    token.context.id = token_id;
    token.context.epoch = current_epoch_;
    token.context.speed = 1.0;
    token.context.output_kind = core::OutputKind::export_;
    token.context.cancel = epochs_.view();
    token.context.clock = nullptr;
    token.context.late_drop_threshold = std::chrono::nanoseconds::zero();
    token.timeline_ts = pts;
    token.clip_plan = true;
    token.clips = core::resolve_clip_requests(content_.timeline, pts);
    for (const core::ClipRequest& req : token.clips) {
      if (std::find(token.active_tracks.begin(), token.active_tracks.end(), req.track) ==
          token.active_tracks.end()) {
        token.active_tracks.push_back(req.track);
      }
    }

    const core::VideoResult result = core::sync_wait(graph_->video().flow().execute(token));
    if (result.status == core::StageStatus::cancelled) {
      return ErrorCode::cancelled;
    }
    if (result.status == core::StageStatus::failed) {
      return ErrorCode::decode_failed;
    }
    if (!committer_.captured.valid()) {
      return ErrorCode::decode_failed;
    }

    const auto* gpu_tex = committer_.captured.as<hal::GpuTexture>();
    if (gpu_tex == nullptr || gpu_tex->native_texture == nullptr || gpu_tex->width == 0 ||
        gpu_tex->height == 0) {
      return ErrorCode::decode_failed;
    }

    const auto* src_pixels = static_cast<const std::uint8_t*>(gpu_tex->native_texture);
    const std::uint32_t src_w = gpu_tex->width;
    const std::uint32_t src_h = gpu_tex->height;
    const bool src_is_rgba = (gpu_tex->format == hal::PixelFormat::rgba8);

    std::vector<std::uint8_t> src_bgra;
    const std::uint8_t* bgra_ptr = src_pixels;
    if (src_is_rgba) {
      src_bgra.resize(static_cast<std::size_t>(src_w) * src_h * 4U);
      const std::size_t count = static_cast<std::size_t>(src_w) * src_h;
      for (std::size_t i = 0; i < count; ++i) {
        src_bgra[i * 4 + 0] = src_pixels[i * 4 + 2];
        src_bgra[i * 4 + 1] = src_pixels[i * 4 + 1];
        src_bgra[i * 4 + 2] = src_pixels[i * 4 + 0];
        src_bgra[i * 4 + 3] = src_pixels[i * 4 + 3];
      }
      bgra_ptr = src_bgra.data();
    }

    GrabbedFrame out;
    out.width = target_size.width;
    out.height = target_size.height;
    out.stride = target_size.width * 4U;
    out.format = hal::PixelFormat::bgra8;
    out.pts = pts;
    out.pixels.resize(static_cast<std::size_t>(out.stride) * out.height);

    if (src_w == target_size.width && src_h == target_size.height) {
      std::memcpy(out.pixels.data(), bgra_ptr, out.pixels.size());
    } else {
      resample_bgra_frame(bgra_ptr, src_w, src_h, out.pixels.data(), target_size.width,
                          target_size.height, options.fill_mode);
    }

    committer_.captured.reset();
    has_grabbed_ = true;
    last_pts_ = pts;
    return out;
  }

  Expected<GrabbedFrame> grab(std::chrono::nanoseconds pts, const GrabOptions& options) {
    std::lock_guard<std::mutex> lock(mutex_);
    return grab_locked(pts, options);
  }

  Status save_locked(std::chrono::nanoseconds pts, std::string_view output_path,
                     const GrabSaveOptions& options) {
    if (!active_ || !encoder_) {
      return ErrorCode::not_ready;
    }
    if (output_path.empty()) {
      return ErrorCode::invalid_argument;
    }
    GrabOptions grab_opts = options.grab;
    if (options.format == hal::ImageEncodeFormat::yuv420p) {
      grab_opts.align_even = true;
    }
    Expected<GrabbedFrame> frame = grab_locked(pts, grab_opts);
    if (!frame) {
      return frame.error();
    }
    hal::ImageInput input;
    input.data = frame.value().pixels.data();
    input.width = frame.value().width;
    input.height = frame.value().height;
    input.stride = frame.value().stride;
    input.format = frame.value().format;

    hal::ImageEncodeOptions enc_opts;
    enc_opts.format = options.format;
    enc_opts.jpeg_quality = options.jpeg_quality;
    enc_opts.color = options.color;
    return encoder_->encode_to_file(input, output_path, enc_opts);
  }

  Status save(std::chrono::nanoseconds pts, std::string_view output_path,
              const GrabSaveOptions& options) {
    std::lock_guard<std::mutex> lock(mutex_);
    return save_locked(pts, output_path, options);
  }

  Expected<std::vector<std::string>> save_batch(
      const std::vector<std::chrono::nanoseconds>& timestamps, std::string_view output_dir,
      std::string_view prefix, const GrabSaveOptions& options) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!active_ || !encoder_) {
      return ErrorCode::not_ready;
    }
    if (output_dir.empty() || timestamps.empty()) {
      return ErrorCode::invalid_argument;
    }

    // 按时间戳升序抓取以最大化解码器复用，最终返回路径仍按调用方原顺序排列。
    std::vector<std::size_t> order(timestamps.size());
    std::iota(order.begin(), order.end(), 0);
    std::sort(order.begin(), order.end(), [&](std::size_t a, std::size_t b) {
      return timestamps[a] < timestamps[b];
    });

    const std::string ext = format_extension(options.format);
    std::vector<std::string> paths(timestamps.size());
    for (const std::size_t idx : order) {
      char num_buf[32];
      std::snprintf(num_buf, sizeof(num_buf), "%04zu", idx);
      std::string file_path(output_dir);
      if (!file_path.empty() && file_path.back() != '/' && file_path.back() != '\\') {
        file_path.push_back('/');
      }
      file_path += prefix;
      file_path += num_buf;
      file_path += ext;

      if (const Status st = save_locked(timestamps[idx], file_path, options); !st.ok()) {
        return st.error();
      }
      paths[idx] = std::move(file_path);
    }
    return paths;
  }

  Status save_contact_sheet(std::string_view output_path, const ContactSheetOptions& options) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!active_ || !encoder_) {
      return ErrorCode::not_ready;
    }
    if (output_path.empty() || options.columns == 0 || options.rows == 0) {
      return ErrorCode::invalid_argument;
    }

    std::vector<std::chrono::nanoseconds> sample_ts = options.timestamps;
    if (sample_ts.empty()) {
      const std::chrono::nanoseconds range_start =
          std::max(std::chrono::nanoseconds::zero(), options.start);
      const std::chrono::nanoseconds range_end =
          options.end > std::chrono::nanoseconds::zero()
              ? std::min(options.end, content_.duration)
              : content_.duration;
      if (range_end <= range_start) {
        return ErrorCode::invalid_argument;
      }
      const std::size_t total_cells =
          static_cast<std::size_t>(options.columns) * static_cast<std::size_t>(options.rows);
      // 末格回退 1ms，避免落在半开区间 [start, end) 之外取到黑帧。
      const std::chrono::nanoseconds last_valid =
          range_end - range_start > std::chrono::milliseconds(1)
              ? (range_end - std::chrono::milliseconds(1))
              : range_start;
      sample_ts.reserve(total_cells);
      for (std::size_t i = 0; i < total_cells; ++i) {
        const double frac =
            total_cells > 1 ? static_cast<double>(i) / static_cast<double>(total_cells - 1) : 0.0;
        const auto offset_ns = static_cast<std::int64_t>(
            std::llround(static_cast<double>((last_valid - range_start).count()) * frac));
        sample_ts.push_back(range_start + std::chrono::nanoseconds(offset_ns));
      }
    }

    const GrabSize cell_size =
        resolve_grab_size(options.cell_width, options.cell_height, content_.canvas_width,
                          content_.canvas_height, /*align_even=*/false);
    if (cell_size.width == 0 || cell_size.height == 0) {
      return ErrorCode::invalid_argument;
    }

    const std::uint32_t cols = options.columns;
    const std::uint32_t rows = std::max<std::uint32_t>(
        options.rows, static_cast<std::uint32_t>((sample_ts.size() + cols - 1U) / cols));
    const std::uint32_t pad = options.padding;
    std::uint32_t sheet_w = cols * cell_size.width + (cols + 1U) * pad;
    std::uint32_t sheet_h = rows * cell_size.height + (rows + 1U) * pad;
    if (options.format == hal::ImageEncodeFormat::yuv420p) {
      sheet_w = (sheet_w + 1U) & ~1U;
      sheet_h = (sheet_h + 1U) & ~1U;
    }

    std::vector<std::uint8_t> canvas(static_cast<std::size_t>(sheet_w) * sheet_h * 4U, 0);
    // 深灰底色区分每格边框（BGRA: 24, 24, 24, 255）
    auto* words = reinterpret_cast<std::uint32_t*>(canvas.data());
    std::fill_n(words, static_cast<std::size_t>(sheet_w) * sheet_h, 0xFF181818U);

    // 升序抓取，按原索引摆放到对应格子。
    std::vector<std::size_t> order(sample_ts.size());
    std::iota(order.begin(), order.end(), 0);
    std::sort(order.begin(), order.end(), [&](std::size_t a, std::size_t b) {
      return sample_ts[a] < sample_ts[b];
    });

    GrabOptions cell_grab;
    cell_grab.width = cell_size.width;
    cell_grab.height = cell_size.height;
    cell_grab.fill_mode = options.fill_mode;

    for (const std::size_t idx : order) {
      Expected<GrabbedFrame> frame = grab_locked(sample_ts[idx], cell_grab);
      if (!frame) {
        return frame.error();
      }
      const auto col = static_cast<std::uint32_t>(idx % cols);
      const auto row = static_cast<std::uint32_t>(idx / cols);
      const std::uint32_t dst_x = pad + col * (cell_size.width + pad);
      const std::uint32_t dst_y = pad + row * (cell_size.height + pad);

      for (std::uint32_t y = 0; y < cell_size.height; ++y) {
        std::memcpy(
            canvas.data() + (static_cast<std::size_t>(dst_y + y) * sheet_w + dst_x) * 4U,
            frame.value().pixels.data() + static_cast<std::size_t>(y) * frame.value().stride,
            static_cast<std::size_t>(cell_size.width) * 4U);
      }
      if (options.draw_timecode) {
        draw_timecode_badge(canvas.data(), sheet_w, sheet_h, dst_x + 4U, dst_y + 4U,
                            cell_size.width > 8U ? cell_size.width - 8U : cell_size.width,
                            cell_size.height > 8U ? cell_size.height - 8U : cell_size.height,
                            format_short_timecode(sample_ts[idx]));
      }
    }

    hal::ImageInput input;
    input.data = canvas.data();
    input.width = sheet_w;
    input.height = sheet_h;
    input.stride = sheet_w * 4U;
    input.format = hal::PixelFormat::bgra8;

    hal::ImageEncodeOptions enc_opts;
    enc_opts.format = options.format;
    enc_opts.jpeg_quality = options.jpeg_quality;
    return encoder_->encode_to_file(input, output_path, enc_opts);
  }

 private:
  mutable std::mutex mutex_;
  bool active_ = false;
  std::shared_ptr<EditorRuntime> runtime_;
  std::shared_ptr<PlayerGraph> graph_;
  PlayerContent content_;
  GrabberConfig config_;
  std::unique_ptr<hal::IImageEncoder> encoder_;
  std::unique_ptr<core::FrameBufferPool> black_pool_;
  CaptureCommitter committer_;
  core::EpochSource epochs_;
  std::uint64_t current_epoch_ = 1;
  core::TokenId next_token_id_ = 1;
  bool has_grabbed_ = false;
  std::chrono::nanoseconds last_pts_{0};
};

MediaFlowGrabber::MediaFlowGrabber() : impl_(std::make_unique<Impl>()) {}
MediaFlowGrabber::~MediaFlowGrabber() = default;

bool MediaFlowGrabber::active() const noexcept { return impl_->active(); }

Expected<GrabbedFrame> MediaFlowGrabber::grab(std::chrono::nanoseconds pts,
                                              const GrabOptions& options) {
  return impl_->grab(pts, options);
}

Status MediaFlowGrabber::save(std::chrono::nanoseconds pts, std::string_view output_path,
                              const GrabSaveOptions& options) {
  return impl_->save(pts, output_path, options);
}

Expected<std::vector<std::string>> MediaFlowGrabber::save_batch(
    const std::vector<std::chrono::nanoseconds>& timestamps, std::string_view output_dir,
    std::string_view prefix, const GrabSaveOptions& options) {
  return impl_->save_batch(timestamps, output_dir, prefix, options);
}

Status MediaFlowGrabber::save_contact_sheet(std::string_view output_path,
                                            const ContactSheetOptions& options) {
  return impl_->save_contact_sheet(output_path, options);
}

Status MediaFlowGrabber::activate(std::shared_ptr<EditorRuntime> runtime,
                                  std::shared_ptr<PlayerGraph> graph, PlayerContent content,
                                  GrabberConfig config, std::uint64_t epoch) {
  return impl_->activate(std::move(runtime), std::move(graph), std::move(content),
                         std::move(config), epoch);
}

void MediaFlowGrabber::update_content(PlayerContent content) {
  impl_->update_content(std::move(content));
}

Status MediaFlowGrabber::deactivate() { return impl_->deactivate(); }

}  // namespace mediaflow::editor
