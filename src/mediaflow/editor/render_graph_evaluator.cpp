// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#include "mediaflow/editor/render_graph_evaluator.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <unordered_map>
#include <utility>

#include "mediaflow/core/coroutine/sync_wait.hpp"
#include "mediaflow/core/executor/serial_executor.hpp"
#include "mediaflow/core/runtime/buffer_pool.hpp"
#include "mediaflow/ffmpeg/display_orientation.hpp"
#include "mediaflow/ffmpeg/media_stream_reader.hpp"
#include "mediaflow/ffmpeg/soft_image_decoder.hpp"
#include "mediaflow/ffmpeg/soft_video_decoder.hpp"
#include "mediaflow/hal/image_decoder.hpp"
#include "mediaflow/hal/video_decoder.hpp"
#include "mediaflow/pipeline/demux_stage.hpp"
#include "mediaflow/pipeline/packet_source.hpp"
#include "mediaflow/pipeline/scrub_planner.hpp"
#include "mediaflow/pipeline/simd/pixel_kernels.hpp"
#include "mediaflow/pipeline/clip_decoder.hpp"
#include "mediaflow/pipeline/video_frame.hpp"

namespace mediaflow::editor {
namespace {

using core::ErrorCode;
using core::Expected;
using core::StageError;
using core::StageStatus;
using core::Status;
using hal::StreamKind;

constexpr hal::ColorInfo kWorkingColor{hal::ColorPrimaries::bt709, hal::TransferFunction::sdr,
                                       hal::MatrixCoefficients::identity, hal::ColorRange::full,
                                       hal::BitDepth::bit8};

bool trace_prewarm_enabled() noexcept {
  static const bool enabled = [] {
    const char* env = std::getenv("MEDIAFLOW_TRACE_PREWARM");
    return env != nullptr && env[0] != '\0' && env[0] != '0';
  }();
  return enabled;
}

// 每帧动态携带的解码元数据包裹：消除下游 Upload/ColorNormalize 对建图期固定分辨率/格式的耦合。
struct DynamicDecodedPacket {
  core::FrameRef raw_frame;
  hal::TextureKind kind = hal::TextureKind::cpu_buffer;
  pipeline::PixelLayout layout = pipeline::PixelLayout::yuv420p;
  std::uint32_t width = 0;
  std::uint32_t height = 0;
  hal::ColorInfo color{};
  int rotation_cw = 0;
  bool flip_horizontal = false;
  double sar_scale_x = 1.0;
  double sar_scale_y = 1.0;
};

struct CpuTextureStorage {
  hal::GpuTexture texture;
  std::vector<std::uint8_t> pixels;
};

core::BufferTraits dynamic_packet_traits() {
  core::BufferTraits traits;
  traits.create = []() -> void* { return new DynamicDecodedPacket{}; };
  traits.destroy = [](void* ptr) { delete static_cast<DynamicDecodedPacket*>(ptr); };
  traits.reset = [](void* ptr) { static_cast<DynamicDecodedPacket*>(ptr)->raw_frame.reset(); };
  return traits;
}

core::BufferTraits cpu_texture_traits(std::uint32_t width, std::uint32_t height) {
  core::BufferTraits traits;
  traits.create = [width, height]() -> void* {
    auto* storage = new CpuTextureStorage{};
    storage->pixels.resize(static_cast<std::size_t>(width) * height * 4U, 0);
    storage->texture.native_texture = storage->pixels.data();
    storage->texture.width = width;
    storage->texture.height = height;
    storage->texture.format = hal::PixelFormat::bgra8;
    storage->texture.kind = hal::TextureKind::cpu_buffer;
    storage->texture.color = kWorkingColor;
    return storage;
  };
  traits.destroy = [](void* ptr) { delete static_cast<CpuTextureStorage*>(ptr); };
  return traits;
}

hal::ColorInfo resolve_source_color(const hal::ColorInfo& container, const hal::ColorInfo& decoded,
                                    std::uint32_t width, std::uint32_t height) noexcept {
  hal::ColorInfo out = container;
  if (out.primaries == hal::ColorPrimaries::unspecified &&
      decoded.primaries != hal::ColorPrimaries::unspecified) {
    out.primaries = decoded.primaries;
  }
  if (out.transfer == hal::TransferFunction::unspecified &&
      decoded.transfer != hal::TransferFunction::unspecified) {
    out.transfer = decoded.transfer;
  }
  if ((out.matrix == hal::MatrixCoefficients::unspecified ||
       out.matrix == hal::MatrixCoefficients::identity) &&
      decoded.matrix != hal::MatrixCoefficients::unspecified &&
      decoded.matrix != hal::MatrixCoefficients::identity) {
    out.matrix = decoded.matrix;
  }
  if (out.range == hal::ColorRange::unspecified && decoded.range != hal::ColorRange::unspecified) {
    out.range = decoded.range;
  }
  if (out.bit_depth == hal::BitDepth::unknown && decoded.bit_depth != hal::BitDepth::unknown) {
    out.bit_depth = decoded.bit_depth;
  }
  if (out.range == hal::ColorRange::unspecified) {
    out.range = hal::ColorRange::limited;
  }
  if (out.matrix == hal::MatrixCoefficients::unspecified ||
      out.matrix == hal::MatrixCoefficients::identity) {
    out.matrix = (width >= 1280U || height >= 720U) ? hal::MatrixCoefficients::bt709
                                                    : hal::MatrixCoefficients::bt601;
  }
  if (out.primaries == hal::ColorPrimaries::unspecified) {
    switch (out.matrix) {
      case hal::MatrixCoefficients::bt601:
        out.primaries = hal::ColorPrimaries::bt601;
        break;
      case hal::MatrixCoefficients::bt2020_ncl:
        out.primaries = hal::ColorPrimaries::bt2020;
        break;
      default:
        out.primaries = hal::ColorPrimaries::bt709;
        break;
    }
  }
  if (out.transfer == hal::TransferFunction::unspecified) {
    out.transfer = hal::TransferFunction::sdr;
  }
  if (out.bit_depth == hal::BitDepth::unknown) {
    out.bit_depth = hal::BitDepth::bit8;
  }
  return out;
}

std::optional<pipeline::PixelLayout> pixel_layout_from_decoded(
    hal::DecodedPixelFormat fmt) noexcept {
  switch (fmt) {
    case hal::DecodedPixelFormat::nv12:
      return pipeline::PixelLayout::nv12;
    case hal::DecodedPixelFormat::yuv420p:
      return pipeline::PixelLayout::yuv420p;
    case hal::DecodedPixelFormat::yuv422p:
      return pipeline::PixelLayout::yuv422p;
    case hal::DecodedPixelFormat::yuv444p:
      return pipeline::PixelLayout::yuv444p;
    case hal::DecodedPixelFormat::yuv420p10le:
    case hal::DecodedPixelFormat::unknown:
      return std::nullopt;
  }
  return std::nullopt;
}

std::optional<hal::PixelFormat> hal_pixel_format_from_layout(
    pipeline::PixelLayout layout) noexcept {
  switch (layout) {
    case pipeline::PixelLayout::nv12:
      return hal::PixelFormat::nv12;
    case pipeline::PixelLayout::yuv420p:
      return hal::PixelFormat::yuv420p;
    case pipeline::PixelLayout::bgra8:
      return hal::PixelFormat::bgra8;
    case pipeline::PixelLayout::rgba8:
      return hal::PixelFormat::rgba8;
    case pipeline::PixelLayout::yuv422p:
    case pipeline::PixelLayout::yuv444p:
      return std::nullopt;
  }
  return std::nullopt;
}

pipeline::PixelLayout pixel_layout_from_hal(hal::PixelFormat fmt) noexcept {
  switch (fmt) {
    case hal::PixelFormat::nv12:
      return pipeline::PixelLayout::nv12;
    case hal::PixelFormat::yuv420p:
      return pipeline::PixelLayout::yuv420p;
    case hal::PixelFormat::rgba8:
      return pipeline::PixelLayout::rgba8;
    case hal::PixelFormat::bgra8:
    default:
      return pipeline::PixelLayout::bgra8;
  }
}

inline std::uint8_t clamp_u8_i32(std::int32_t v) noexcept {
  if (v < 0) return 0;
  if (v > 255) return 255;
  return static_cast<std::uint8_t>(v);
}

void convert_planar_yuv_to_bgra_scalar(const std::uint8_t* src, std::uint32_t width,
                                       std::uint32_t height, pipeline::PixelLayout layout,
                                       const pipeline::simd::IntMatrixQ13& m,
                                       std::uint8_t* dst) noexcept {
  const std::size_t y_size = static_cast<std::size_t>(width) * height;
  const std::uint32_t cw =
      (layout == pipeline::PixelLayout::yuv444p) ? width : (width + 1U) / 2U;
  const std::uint32_t ch =
      (layout == pipeline::PixelLayout::yuv420p) ? (height + 1U) / 2U : height;
  const std::uint8_t* y_plane = src;
  const std::uint8_t* u_plane = src + y_size;
  const std::uint8_t* v_plane = u_plane + static_cast<std::size_t>(cw) * ch;
  const bool half_x = (layout != pipeline::PixelLayout::yuv444p);
  const bool half_y = (layout == pipeline::PixelLayout::yuv420p);

  for (std::uint32_t y = 0; y < height; ++y) {
    const std::uint32_t cy = half_y ? (y >> 1U) : y;
    const std::uint8_t* y_row = y_plane + static_cast<std::size_t>(y) * width;
    const std::uint8_t* u_row = u_plane + static_cast<std::size_t>(cy) * cw;
    const std::uint8_t* v_row = v_plane + static_cast<std::size_t>(cy) * cw;
    std::uint8_t* out_row = dst + static_cast<std::size_t>(y) * width * 4U;
    for (std::uint32_t x = 0; x < width; ++x) {
      const std::uint32_t cx = half_x ? (x >> 1U) : x;
      const std::int32_t yd = static_cast<std::int32_t>(y_row[x]) - m.y_offset;
      const std::int32_t ud = static_cast<std::int32_t>(u_row[cx]) - 128;
      const std::int32_t vd = static_cast<std::int32_t>(v_row[cx]) - 128;
      const std::int32_t r = (yd * m.y_scale + vd * m.r_v + 4096) >> 13;
      const std::int32_t g = (yd * m.y_scale + ud * m.g_u + vd * m.g_v + 4096) >> 13;
      const std::int32_t b = (yd * m.y_scale + ud * m.b_u + 4096) >> 13;
      out_row[x * 4U + 0] = clamp_u8_i32(b);
      out_row[x * 4U + 1] = clamp_u8_i32(g);
      out_row[x * 4U + 2] = clamp_u8_i32(r);
      out_row[x * 4U + 3] = 255U;
    }
  }
}

void transform_bgra_cpu(const std::uint8_t* src, std::uint32_t src_w, std::uint32_t src_h,
                        double scale_x, double scale_y, bool flip_h, int rotation_cw,
                        std::uint8_t* dst, std::uint32_t dst_w, std::uint32_t dst_h) noexcept {
  const auto mid_w = static_cast<std::uint32_t>(
      std::max<long long>(1, static_cast<long long>(std::llround(src_w * scale_x))));
  const auto mid_h = static_cast<std::uint32_t>(
      std::max<long long>(1, static_cast<long long>(std::llround(src_h * scale_y))));
  const auto* src_u32 = reinterpret_cast<const std::uint32_t*>(src);
  auto* dst_u32 = reinterpret_cast<std::uint32_t*>(dst);
  for (std::uint32_t dy = 0; dy < dst_h; ++dy) {
    for (std::uint32_t dx = 0; dx < dst_w; ++dx) {
      std::uint32_t mx = dx;
      std::uint32_t my = dy;
      switch (rotation_cw) {
        case 90:
          mx = dy;
          my = mid_h - 1U - dx;
          break;
        case 180:
          mx = mid_w - 1U - dx;
          my = mid_h - 1U - dy;
          break;
        case 270:
          mx = mid_w - 1U - dy;
          my = dx;
          break;
        default:
          break;
      }
      if (flip_h) {
        mx = mid_w - 1U - mx;
      }
      const std::uint32_t sx =
          std::min<std::uint32_t>(static_cast<std::uint32_t>(mx / scale_x), src_w - 1U);
      const std::uint32_t sy =
          std::min<std::uint32_t>(static_cast<std::uint32_t>(my / scale_y), src_h - 1U);
      dst_u32[static_cast<std::size_t>(dy) * dst_w + dx] =
          src_u32[static_cast<std::size_t>(sy) * src_w + sx];
    }
  }
}

std::unique_ptr<hal::IVideoDecoder> create_video_decoder(const core::BackendRegistry& backends,
                                                         const std::string& name,
                                                         bool single_thread) {
  if (!name.empty()) {
    auto created = backends.create(core::BackendKind::decoder, name);
    if (created && created.value() != nullptr) {
      if (auto* adapter = dynamic_cast<hal::VideoDecoderBackend*>(created.value().get());
          adapter != nullptr) {
        if (auto dec = adapter->take_decoder()) {
          return dec;
        }
      }
    }
    return nullptr;
  }
  ffmpeg::SoftDecoderOptions opts;
  if (single_thread) {
    opts.thread_count = 1;
  }
  return std::make_unique<ffmpeg::FFmpegSoftVideoDecoder>(opts);
}

std::vector<std::unique_ptr<hal::IImageDecoder>> create_image_decoders(
    const core::BackendRegistry& backends) {
  std::vector<std::unique_ptr<hal::IImageDecoder>> decoders;
  for (const core::BackendInfo& info : backends.available(core::BackendKind::image_decoder)) {
    auto created = backends.create(core::BackendKind::image_decoder, info.name);
    if (created && created.value() != nullptr) {
      if (auto* raw = dynamic_cast<hal::IImageDecoder*>(created.value().get()); raw != nullptr) {
        created.value().release();
        decoders.emplace_back(raw);
      }
    }
  }
  decoders.push_back(std::make_unique<ffmpeg::FFmpegSoftImageDecoder>());
  return decoders;
}

std::array<float, 16> transform_matrix(const core::LayerTransform& transform) noexcept {
  return {static_cast<float>(transform.scale_x), 0.0F, 0.0F, 0.0F,
          0.0F, static_cast<float>(transform.scale_y), 0.0F, 0.0F,
          0.0F, 0.0F, 1.0F, 0.0F,
          static_cast<float>(transform.translate_x),
          static_cast<float>(transform.translate_y), 0.0F, 1.0F};
}

pipeline::simd::IntMatrixQ13 select_yuv_matrix(const hal::ColorInfo& color) noexcept {
  const bool full = color.range == hal::ColorRange::full;
  const bool bt601 = color.matrix == hal::MatrixCoefficients::bt601;
  pipeline::simd::IntMatrixQ13 m{};
  if (full) {
    m.y_offset = 0;
    m.y_scale = 8192;
    if (bt601) {
      m.r_v = 11485;
      m.g_u = -2819;
      m.g_v = -5850;
      m.b_u = 14516;
    } else {
      m.r_v = 12901;
      m.g_u = -1535;
      m.g_v = -3835;
      m.b_u = 15201;
    }
  } else {
    m.y_offset = 16;
    m.y_scale = 9539;
    if (bt601) {
      m.r_v = 13074;
      m.g_u = -3209;
      m.g_v = -6660;
      m.b_u = 16525;
    } else {
      m.r_v = 14686;
      m.g_u = -1747;
      m.g_v = -4365;
      m.b_u = 17305;
    }
  }
  return m;
}

core::Task<void> yield_executor(core::Executor& exec) {
  co_await core::schedule_on(exec);
  co_return;
}

// 单会话独占包源（直接操作本会话私有的 MediaStreamReader）。
class SessionPacketSource final : public pipeline::IEncodedPacketSource {
 public:
  explicit SessionPacketSource(ffmpeg::MediaStreamReader& reader) : reader_(reader) {}

  Expected<pipeline::SourcePacket> next(const pipeline::SourceReadContext& context,
                                        hal::StreamKind kind) override {
    std::lock_guard<std::mutex> lock(mutex_);
    if (context.epoch < epoch_) {
      return ErrorCode::cancelled;
    }
    Expected<ffmpeg::EncodedPacket> pkt = core::sync_wait(reader_.next_packet(kind));
    if (!pkt) {
      return pkt.error();
    }
    return pipeline::SourcePacket{std::move(pkt).value(), false};
  }

  Status seek(const pipeline::SourceReadContext& context,
              std::chrono::nanoseconds timeline_ts) override {
    std::lock_guard<std::mutex> lock(mutex_);
    if (context.epoch < epoch_) {
      return ErrorCode::cancelled;
    }
    reader_.set_abort(false);
    return reader_.seek(timeline_ts);
  }

  Status flush(const pipeline::SourceReadContext& context) override {
    std::lock_guard<std::mutex> lock(mutex_);
    if (context.epoch < epoch_) {
      return ErrorCode::cancelled;
    }
    reader_.set_abort(false);
    return reader_.flush();
  }

  void abort_in_flight() noexcept { reader_.set_abort(true); }
  void clear_abort() noexcept { reader_.set_abort(false); }

  void adopt_epoch(std::uint64_t epoch) noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    reader_.set_abort(false);
    epoch_ = epoch;
  }

  Status reposition(std::uint64_t epoch, std::chrono::nanoseconds target) {
    std::lock_guard<std::mutex> lock(mutex_);
    reader_.set_abort(false);
    if (const Status sought = reader_.seek(target); !sought.ok()) {
      return sought;
    }
    epoch_ = epoch;
    return {};
  }

 private:
  ffmpeg::MediaStreamReader& reader_;
  std::mutex mutex_;
  std::uint64_t epoch_ = 0;
};

// 同源探测元数据缓存：同一路径文件的解码像素格式/分辨率/VUI 色彩/首选后端只探测一次，
// 同源后续片段或冷却重开时免去重复创建单线程探测解码器与首帧解码开销。
struct SourceProbeMeta {
  std::string decoder_backend;
  std::uint32_t decoded_width = 0;
  std::uint32_t decoded_height = 0;
  pipeline::PixelLayout layout = pipeline::PixelLayout::yuv420p;
  hal::TextureKind texture_kind = hal::TextureKind::cpu_buffer;
  hal::ColorInfo source_color{};
};

struct SourceProbeCache {
  std::mutex mutex;
  std::unordered_map<std::string, SourceProbeMeta> entries;

  std::optional<SourceProbeMeta> find(const std::string& path) {
    std::lock_guard<std::mutex> lock(mutex);
    const auto it = entries.find(path);
    if (it == entries.end()) {
      return std::nullopt;
    }
    return it->second;
  }

  void store(const std::string& path, SourceProbeMeta meta) {
    std::lock_guard<std::mutex> lock(mutex);
    entries.insert_or_assign(path, std::move(meta));
  }

  void clear() {
    std::lock_guard<std::mutex> lock(mutex);
    entries.clear();
  }
};

// 真实片段解码会话：按 ClipId 独立持有 Reader + DemuxStage + ClipDecoder（复用了全部
// B 帧重排、倒放、长 GOP 预算与 Scrub 优化）。
class RealClipDecodeSession final : public pipeline::IClipDecodeSession {
 public:
  RealClipDecodeSession(std::string path, const core::BackendRegistry& backends,
                        core::SerialExecutor& io_exec, core::SerialExecutor& decode_exec,
                        std::uint32_t fps_numerator, bool prefer_platform_buffer,
                        SourceProbeCache* probe_cache)
      : path_(std::move(path)),
        backends_(backends),
        io_exec_(io_exec),
        decode_exec_(decode_exec),
        fps_numerator_(fps_numerator),
        prefer_platform_buffer_(prefer_platform_buffer),
        probe_cache_(probe_cache) {}

  ~RealClipDecodeSession() override { close(); }

  Status open_container() override {
    if (reader_ != nullptr) {
      return {};
    }
    ffmpeg::ReaderOptions opts;
    opts.subscribed_kinds = 1U << static_cast<unsigned>(StreamKind::video);
    auto reader = std::make_unique<ffmpeg::MediaStreamReader>(opts);
    Expected<ffmpeg::ContainerInfo> opened = reader->open(path_);
    if (!opened) {
      return opened.error();
    }
    const ffmpeg::StreamInfo* video = nullptr;
    for (const ffmpeg::StreamInfo& s : opened.value().streams) {
      if (s.kind == StreamKind::video) {
        video = &s;
        break;
      }
    }
    if (video == nullptr) {
      return ErrorCode::container_open_failed;
    }
    width_ = video->video.width;
    height_ = video->video.height;
    rotation_cw_ = video->video.rotation_cw;
    flip_horizontal_ = video->video.flip_horizontal;
    sar_num_ = video->video.sar_num;
    sar_den_ = video->video.sar_den;
    codec_name_ = video->video.codec_name;
    source_color_ = video->video.color;
    parameter_sets_.clear();
    parameter_sets_.reserve(video->video.parameter_sets.size());
    for (const std::span<const std::uint8_t> set : video->video.parameter_sets) {
      parameter_sets_.emplace_back(set.begin(), set.end());
    }

    // 优先命中同源路径探测缓存：跳过单线程探测解码器创建与首帧试解（1080p 可省 50~100ms）。
    bool probed = false;
    if (probe_cache_ != nullptr) {
      if (const std::optional<SourceProbeMeta> cached = probe_cache_->find(path_);
          cached.has_value()) {
        decoder_backend_ = cached->decoder_backend;
        decoded_width_ = cached->decoded_width;
        decoded_height_ = cached->decoded_height;
        layout_ = cached->layout;
        texture_kind_ = cached->texture_kind;
        source_color_ = cached->source_color;
        probed = true;
      }
    }

    // 探测首帧像素格式与 VUI 色彩（单线程轻量探测，完即销毁临时探测解码器）。
    if (!probed) {
      std::vector<std::string> candidates;
      for (const core::BackendInfo& info : backends_.available(core::BackendKind::decoder)) {
        candidates.push_back(info.name);
      }
      candidates.emplace_back();

      Status last_err = ErrorCode::decode_failed;
      for (const std::string& candidate : candidates) {
        auto dec = create_video_decoder(backends_, candidate, /*single_thread=*/true);
        if (!dec) continue;
        if (const Status st = dec->configure(build_decoder_config()); !st.ok()) {
          last_err = st;
          continue;
        }
        if (const Status rw = reader->seek(std::chrono::nanoseconds::zero()); !rw.ok()) {
          return rw;
        }
        core::VideoToken probe_token;
        std::optional<hal::DecodedFrame> first;
        for (std::size_t i = 0; i < 1024 && !first.has_value(); ++i) {
          auto pkt = core::sync_wait(reader->next_packet(StreamKind::video));
          if (!pkt) {
            if (pkt.error() == ErrorCode::container_eof) {
              static_cast<void>(dec->signal_end_of_stream());
              auto drained = core::sync_wait(dec->retrieve(probe_token));
              if (drained && drained.value().frame.valid()) {
                first = std::move(drained.value());
              }
            }
            break;
          }
          if (!dec->submit_packet(pkt.value()).ok()) break;
          auto frame = core::sync_wait(dec->retrieve(probe_token));
          if (frame && frame.value().frame.valid()) {
            first = std::move(frame.value());
          } else if (!frame && frame.error() != ErrorCode::not_ready) {
            break;
          }
        }
        if (first.has_value() && first->width > 0 && first->height > 0) {
          const auto mapped = pixel_layout_from_decoded(first->pixel_format);
          if (!mapped.has_value()) {
            last_err = ErrorCode::unsupported_format;
            continue;
          }
          decoder_backend_ = candidate;
          decoded_width_ = first->width;
          decoded_height_ = first->height;
          layout_ = *mapped;
          texture_kind_ = first->texture_kind;
          source_color_ = resolve_source_color(video->video.color, first->color, first->width,
                                               first->height);
          if (probe_cache_ != nullptr) {
            probe_cache_->store(path_, SourceProbeMeta{decoder_backend_, decoded_width_,
                                                       decoded_height_, layout_, texture_kind_,
                                                       source_color_});
          }
          probed = true;
          break;
        }
      }
      if (!probed) {
        return last_err;
      }
      if (const Status rw = reader->seek(std::chrono::nanoseconds::zero()); !rw.ok()) {
        return rw;
      }
    }
    reader_ = std::move(reader);
    packets_ = std::make_unique<SessionPacketSource>(*reader_);
    return {};
  }

  Status configure_decoder() override {
    std::lock_guard<std::mutex> lock(configure_mutex_);
    if (clip_decoder_ != nullptr) {
      return {};
    }
    if (reader_ == nullptr || packets_ == nullptr) {
      return ErrorCode::not_ready;
    }
    if (demux_ == nullptr) {
      pipeline::DemuxStage::Config cfg;
      cfg.consumer = 1;
      demux_ = std::make_unique<pipeline::DemuxStage>(*packets_, io_exec_, decode_exec_, cfg);
    }
    auto decoder = create_video_decoder(backends_, decoder_backend_, /*single_thread=*/false);
    if (!decoder) {
      decoder = std::make_unique<ffmpeg::FFmpegSoftVideoDecoder>();
    }
    pipeline::VideoDecodeConfig decode_cfg;
    decode_cfg.decoder = build_decoder_config();
    clip_decoder_ = std::make_unique<pipeline::ClipDecoder>(
        "fg.clip_decode", decode_exec_, std::move(decoder), *demux_, std::move(decode_cfg));
    return {};
  }

  void on_handoff_to_clip(core::ClipId /*new_clip_id*/) noexcept override {
    // ClipDecoder::decode 检测到 request.clip_id 变化时会自动 flush + seek 新区间。
  }

  void close() noexcept override {
    if (packets_ != nullptr) {
      packets_->abort_in_flight();
    }
    if (demux_ != nullptr) {
      demux_->abort(/*preserve_cache=*/false);
      if (demux_->in_flight() > 0) {
        core::sync_wait(yield_executor(io_exec_));
      }
    }
    clip_decoder_.reset();
    demux_.reset();
    packets_.reset();
    reader_.reset();
  }

  core::Task<core::VideoResult> decode(const core::ClipDecodeOp& op,
                                       const core::VideoToken& parent_token,
                                       const core::Metrics* metrics) {
    if (clip_decoder_ == nullptr) {
      co_return core::VideoResult::failed(StageError::execution_failed);
    }
    clip_decoder_->set_metrics(metrics);
    core::VideoToken sub = parent_token;
    sub.clip_plan = true;
    sub.active_tracks.assign(1, op.track_id);
    core::ClipRequest req;
    req.track = op.track_id;
    req.clip_id = op.clip_id;
    req.source = op.source_id;
    req.layer = op.layer;
    req.source_ts = op.source_ts;
    req.source_in = op.source_in;
    req.source_out = op.source_out;
    req.speed = op.speed;
    req.reversed = op.reversed;
    sub.clips.assign(1, req);
    co_return co_await clip_decoder_->decode(sub);
  }

  void fill_meta(DynamicDecodedPacket& dst) const noexcept {
    const ffmpeg::DisplayGeometry geo = ffmpeg::compute_display_geometry(
        decoded_width_, decoded_height_, sar_num_, sar_den_,
        ffmpeg::DisplayOrientation{rotation_cw_, flip_horizontal_});
    dst.kind = texture_kind_;
    dst.layout = layout_;
    dst.width = decoded_width_;
    dst.height = decoded_height_;
    dst.color = source_color_;
    dst.rotation_cw = geo.orientation.rotation_cw;
    dst.flip_horizontal = geo.orientation.flip_horizontal;
    dst.sar_scale_x = geo.sar_scale_x;
    dst.sar_scale_y = geo.sar_scale_y;
  }

  void abort_in_flight(bool permanent) noexcept {
    if (packets_ != nullptr) {
      packets_->abort_in_flight();
    }
    if (demux_ != nullptr) {
      demux_->abort(/*preserve_cache=*/!permanent);
    }
  }

  void quiesce() noexcept {
    continued_epoch_ = 0;
    if (demux_ != nullptr) {
      demux_->abort(/*preserve_cache=*/true);
    }
  }

  void resume() noexcept {
    if (packets_ != nullptr) {
      packets_->clear_abort();
    }
    if (demux_ != nullptr) {
      demux_->clear_abort();
    }
  }

  bool can_continue_sequentially(const core::ClipRequest& request,
                                 const core::ScrubHint& scrub_hint) noexcept {
    if (request.reversed || clip_decoder_ == nullptr || reader_ == nullptr || demux_ == nullptr) {
      scrub_planner_.reset();
      return false;
    }
    if (reader_->io_interrupted() || !demux_->can_continue()) {
      scrub_planner_.reset();
      return false;
    }
    const pipeline::DecodeCursorSnapshot cur = clip_decoder_->cursor_snapshot();
    if (!cur.active || !cur.can_continue_forward || !cur.has_clip || cur.reversed ||
        cur.exhausted || cur.has_evicted || cur.clip_id != request.clip_id ||
        cur.source != request.source || !cur.last_decoded_pts.has_value()) {
      scrub_planner_.reset();
      return false;
    }
    const bool keyframe_jump =
        scrub_hint.active && scrub_hint.accuracy == core::SeekAccuracy::keyframe;
    const std::chrono::nanoseconds lower_bound =
        cur.earliest_cached_pts.has_value() ? *cur.earliest_cached_pts : *cur.last_decoded_pts;
    if (request.source_ts < lower_bound) {
      scrub_planner_.reset();
      return false;
    }
    if (!keyframe_jump && request.source_ts <= *cur.last_decoded_pts) {
      return true;
    }
    scrub_planner_.mark_decoded(*cur.last_decoded_pts);
    core::VideoToken plan_token;
    plan_token.scrub = scrub_hint;
    if (!plan_token.scrub.active) {
      plan_token.scrub.direction = (request.source_ts >= *cur.last_decoded_pts) ? 1 : -1;
    }
    const core::KeyframeIndex& kf = reader_->video_keyframes();
    const pipeline::ScrubPlan plan = scrub_planner_.plan(plan_token, request.source_ts, kf);
    return plan.mode == pipeline::ScrubSeekMode::sequential && !plan.flush;
  }

  Status position_for_epoch(std::uint64_t epoch, const core::ClipRequest& request,
                            const core::ScrubHint& hint, bool force_reposition) {
    if (packets_ == nullptr || demux_ == nullptr) {
      return {};
    }
    demux_->abort(/*preserve_cache=*/true);
    if (demux_->in_flight() > 0) {
      core::sync_wait(yield_executor(io_exec_));
    }
    if (!force_reposition && can_continue_sequentially(request, hint)) {
      continued_epoch_ = epoch;
      packets_->adopt_epoch(epoch);
      return {};
    }
    scrub_planner_.reset();
    continued_epoch_ = 0;
    packets_->abort_in_flight();
    demux_->set_epoch(epoch);
    if (demux_->in_flight() > 0) {
      core::sync_wait(yield_executor(io_exec_));
    }
    return packets_->reposition(epoch, request.source_ts);
  }

  void set_inactive_epoch(std::uint64_t epoch) {
    continued_epoch_ = 0;
    if (demux_ != nullptr) {
      demux_->set_epoch(epoch);
    }
  }

  void reset_local_for_epoch(std::uint64_t epoch, std::chrono::nanoseconds source_ts) {
    if (demux_ == nullptr) {
      return;
    }
    if (continued_epoch_ == epoch) {
      demux_->continue_after_epoch(epoch, source_ts);
    } else {
      demux_->reset_after_reposition(epoch, source_ts);
    }
  }

  std::uint64_t reader_seeks() const noexcept {
    return reader_ != nullptr ? reader_->stats().seek_count : 0;
  }

  std::uint64_t decoder_flushes() const noexcept {
    return clip_decoder_ != nullptr ? clip_decoder_->flush_count() : 0;
  }

 private:
  hal::DecoderConfig build_decoder_config() const {
    hal::DecoderConfig cfg;
    cfg.selected_capabilities.codec =
        codec_name_.empty() ? std::string_view("h264") : std::string_view(codec_name_);
    cfg.selected_capabilities.max_width = 8192;
    cfg.selected_capabilities.max_height = 8192;
    cfg.selected_capabilities.max_session_count = 1;
    cfg.selected_capabilities.supports_adaptive_resolution = true;
    cfg.width = width_;
    cfg.height = height_;
    cfg.fps_numerator = fps_numerator_;
    cfg.fps_denominator = 1;
    cfg.output_color = source_color_;
    cfg.prefer_platform_buffer = prefer_platform_buffer_;
    cfg.parameter_sets.reserve(parameter_sets_.size());
    for (const auto& ps : parameter_sets_) {
      cfg.parameter_sets.emplace_back(ps);
    }
    return cfg;
  }

  std::string path_;
  const core::BackendRegistry& backends_;
  core::SerialExecutor& io_exec_;
  core::SerialExecutor& decode_exec_;
  std::uint32_t fps_numerator_ = 30;
  bool prefer_platform_buffer_ = false;
  SourceProbeCache* probe_cache_ = nullptr;
  std::mutex configure_mutex_;

  std::unique_ptr<ffmpeg::MediaStreamReader> reader_;
  std::unique_ptr<SessionPacketSource> packets_;
  std::unique_ptr<pipeline::DemuxStage> demux_;
  std::unique_ptr<pipeline::ClipDecoder> clip_decoder_;

  std::vector<std::vector<std::uint8_t>> parameter_sets_;
  std::string codec_name_;
  std::string decoder_backend_;
  std::uint32_t width_ = 0;
  std::uint32_t height_ = 0;
  std::uint32_t decoded_width_ = 0;
  std::uint32_t decoded_height_ = 0;
  pipeline::PixelLayout layout_ = pipeline::PixelLayout::yuv420p;
  hal::TextureKind texture_kind_ = hal::TextureKind::cpu_buffer;
  hal::ColorInfo source_color_{};
  int rotation_cw_ = 0;
  bool flip_horizontal_ = false;
  std::uint32_t sar_num_ = 1;
  std::uint32_t sar_den_ = 1;
  std::uint64_t continued_epoch_ = 0;
  pipeline::ScrubPlanner scrub_planner_;
};

}  // namespace

struct RenderGraphEvaluator::Impl {
  Impl(EditorRuntime& rt, hal::IRenderer& rend, RenderGraphConfig cfg)
      : runtime(rt),
        renderer(rend),
        config(cfg),
        packet_pool(dynamic_packet_traits(), 32),
        image_decoders(create_image_decoders(rt.backends)),
        session_manager(
            cfg.session_config,
            [this](core::ClipId clip_id, core::SourceId source_id)
                -> std::unique_ptr<pipeline::IClipDecodeSession> {
              std::string path;
              {
                std::lock_guard<std::mutex> lock(sources_mutex);
                const auto it = sources.find(source_id);
                if (it == sources.end()) {
                  return nullptr;
                }
                path = it->second.path;
              }
              return std::make_unique<RealClipDecodeSession>(
                  std::move(path), runtime.backends, clip_io_exec(clip_id),
                  clip_decode_exec(clip_id), runtime.clock.fps_numerator(),
                  renderer.color_processor() != nullptr, &probe_cache);
            }) {}

  ~Impl() { shutdown(); }

  core::SerialExecutor& clip_decode_exec(core::ClipId clip_id) {
    std::lock_guard<std::mutex> lock(exec_mutex);
    auto it = clip_decode_execs.find(clip_id);
    if (it == clip_decode_execs.end()) {
      it = clip_decode_execs
               .emplace(clip_id, std::make_unique<core::SerialExecutor>(runtime.pool))
               .first;
    }
    return *it->second;
  }

  core::SerialExecutor& clip_io_exec(core::ClipId clip_id) {
    std::lock_guard<std::mutex> lock(exec_mutex);
    auto it = clip_io_execs.find(clip_id);
    if (it == clip_io_execs.end()) {
      it = clip_io_execs
               .emplace(clip_id, std::make_unique<core::SerialExecutor>(runtime.pool))
               .first;
    }
    return *it->second;
  }

  core::Executor& gpu_or_render_exec() noexcept {
    if (renderer.color_processor() != nullptr) {
      return renderer.context().executor();
    }
    return runtime.render;
  }

  core::FrameBufferPool& cpu_bgra_pool(std::uint32_t w, std::uint32_t h) {
    const std::uint64_t key = (static_cast<std::uint64_t>(w) << 32U) | h;
    std::lock_guard<std::mutex> lock(cpu_pools_mutex);
    auto it = cpu_pools.find(key);
    if (it == cpu_pools.end()) {
      it = cpu_pools
               .emplace(key, std::make_unique<core::FrameBufferPool>(cpu_texture_traits(w, h), 8))
               .first;
    }
    return *it->second;
  }

  Status ensure_renderer_configured(std::uint32_t width, std::uint32_t height) {
    const hal::TextureKind out_kind =
        (config.prefer_gpu_native_output && renderer.color_processor() != nullptr)
            ? hal::TextureKind::native_texture
            : hal::TextureKind::cpu_buffer;
    if (renderer_configured && configured_w == width && configured_h == height &&
        configured_kind == out_kind) {
      return {};
    }
    hal::RendererConfig rcfg;
    rcfg.output = hal::TextureDescriptor{out_kind, hal::PixelFormat::bgra8, width, height};
    rcfg.output_color = kWorkingColor;
    const Status st = renderer.configure(rcfg);
    if (st.ok()) {
      renderer_configured = true;
      configured_w = width;
      configured_h = height;
      configured_kind = out_kind;
    }
    return st;
  }

  void shutdown() noexcept {
    session_manager.clear_idle();
    {
      std::lock_guard<std::mutex> lock(image_cache_mutex);
      image_cache.clear();
    }
    {
      std::lock_guard<std::mutex> lock(cpu_pools_mutex);
      cpu_pools.clear();
    }
  }

  EditorRuntime& runtime;
  hal::IRenderer& renderer;
  RenderGraphConfig config;

  std::mutex sources_mutex;
  std::unordered_map<core::SourceId, SourceEntry> sources;
  SourceProbeCache probe_cache;

  std::mutex exec_mutex;
  std::unordered_map<core::ClipId, std::unique_ptr<core::SerialExecutor>> clip_decode_execs;
  std::unordered_map<core::ClipId, std::unique_ptr<core::SerialExecutor>> clip_io_execs;

  core::FrameBufferPool packet_pool;

  std::mutex cpu_pools_mutex;
  std::unordered_map<std::uint64_t, std::unique_ptr<core::FrameBufferPool>> cpu_pools;

  std::vector<std::unique_ptr<hal::IImageDecoder>> image_decoders;
  std::mutex image_cache_mutex;
  std::unordered_map<core::SourceId, core::FrameRef> image_cache;

  bool renderer_configured = false;
  std::uint32_t configured_w = 0;
  std::uint32_t configured_h = 0;
  hal::TextureKind configured_kind = hal::TextureKind::cpu_buffer;

  // 声明在 clip_decode_execs / clip_io_execs 之后，析构时先销毁会话再毁执行器。
  pipeline::ClipSessionManager session_manager;
};

RenderGraphEvaluator::RenderGraphEvaluator(EditorRuntime& runtime, hal::IRenderer& renderer,
                                           RenderGraphConfig config)
    : impl_(std::make_unique<Impl>(runtime, renderer, config)) {}

RenderGraphEvaluator::~RenderGraphEvaluator() = default;

void RenderGraphEvaluator::set_sources(std::unordered_map<core::SourceId, SourceEntry> sources) {
  std::lock_guard<std::mutex> lock(impl_->sources_mutex);
  impl_->sources = std::move(sources);
}

void RenderGraphEvaluator::set_track_count(std::size_t track_count) noexcept {
  // 纯闲置 cooldown 槽数与有效视频轨道数按比例挂钩（约 0.5x，夹在 [1, soft_max / 3]）：
  // 当前帧活跃片段受 active_now_clips 保护不计入闲置槽，避免多段切点/Scrub 堆积过多冗余解码器。
  const std::size_t soft_cap =
      std::max<std::size_t>(1U, impl_->config.session_config.soft_max_decoders / 3U);
  const std::size_t proportional = (track_count + 1U) / 2U;
  const std::size_t idle_limit = std::clamp<std::size_t>(proportional, 1U, soft_cap);
  impl_->session_manager.set_max_idle_cooldown_sessions(idle_limit);
}

void RenderGraphEvaluator::set_prefer_gpu_native_output(bool prefer_native) noexcept {
  impl_->config.prefer_gpu_native_output = prefer_native;
  impl_->renderer_configured = false;
}

core::Executor& RenderGraphEvaluator::executor_for(const core::RenderNode& node) noexcept {
  if (const auto* dec = std::get_if<core::ClipDecodeOp>(&node.op)) {
    return impl_->clip_decode_exec(dec->clip_id);
  }
  return impl_->gpu_or_render_exec();
}

core::Task<core::NodeOutputs> RenderGraphEvaluator::evaluate(
    const core::RenderNode& node, const std::vector<core::EvaluatedInput>& inputs,
    const core::VideoToken& token) {
  if (token.cancelled()) {
    co_return core::NodeOutputs::cancelled();
  }

  // ---- 1. ClipDecodeOp --------------------------------------------------
  if (const auto* dec = std::get_if<core::ClipDecodeOp>(&node.op)) {
    auto guard = impl_->session_manager.acquire_active(dec->clip_id, dec->source_id);
    if (!guard) {
      co_return core::NodeOutputs::failed(StageError::execution_failed);
    }
    auto* sess = static_cast<RealClipDecodeSession*>(guard.value().get());
    core::VideoResult decoded = co_await sess->decode(*dec, token, impl_->runtime.metrics);
    if (decoded.status != StageStatus::ok) {
      co_return core::NodeOutputs::status_only(decoded.status, decoded.error);
    }
    core::BufferHandle pkt_h = impl_->packet_pool.acquire();
    if (!pkt_h.valid()) {
      co_return core::NodeOutputs::failed(StageError::execution_failed);
    }
    auto* pkt = pkt_h.as<DynamicDecodedPacket>();
    sess->fill_meta(*pkt);
    pkt->raw_frame = std::move(decoded.frame);
    co_return core::NodeOutputs::single(core::FrameRef(std::move(pkt_h)));
  }

  // ---- 2. ImageLoadOp ---------------------------------------------------
  if (const auto* img = std::get_if<core::ImageLoadOp>(&node.op)) {
    {
      std::lock_guard<std::mutex> lock(impl_->image_cache_mutex);
      if (const auto it = impl_->image_cache.find(img->source_id); it != impl_->image_cache.end()) {
        co_return core::NodeOutputs::single(it->second);
      }
    }
    std::string path;
    {
      std::lock_guard<std::mutex> lock(impl_->sources_mutex);
      const auto it = impl_->sources.find(img->source_id);
      if (it == impl_->sources.end()) {
        co_return core::NodeOutputs::failed(StageError::execution_failed);
      }
      path = it->second.path;
    }
    hal::ImageDecodeOptions opts;
    opts.max_width = 4096U;
    opts.max_height = 4096U;
    std::optional<hal::DecodedImage> decoded_img;
    for (auto& dec : impl_->image_decoders) {
      if (!dec) continue;
      auto res = dec->decode_file(path, opts);
      if (res && res.value().frame.valid()) {
        decoded_img = std::move(res.value());
        break;
      }
    }
    if (!decoded_img.has_value()) {
      co_return core::NodeOutputs::failed(StageError::execution_failed);
    }
    core::BufferHandle pkt_h = impl_->packet_pool.acquire();
    if (!pkt_h.valid()) {
      co_return core::NodeOutputs::failed(StageError::execution_failed);
    }
    auto* pkt = pkt_h.as<DynamicDecodedPacket>();
    pkt->raw_frame = std::move(decoded_img->frame);
    pkt->kind = hal::TextureKind::cpu_buffer;
    pkt->layout = pixel_layout_from_hal(decoded_img->format);
    pkt->width = decoded_img->width;
    pkt->height = decoded_img->height;
    pkt->color = decoded_img->color;
    core::FrameRef cached(std::move(pkt_h));
    {
      std::lock_guard<std::mutex> lock(impl_->image_cache_mutex);
      impl_->image_cache.emplace(img->source_id, cached);
    }
    co_return core::NodeOutputs::single(std::move(cached));
  }

  // ---- 3. ColorNormalizeOp (动态 FrameMeta，无状态 GPU / CPU 双路径) ----
  if (std::holds_alternative<core::ColorNormalizeOp>(node.op)) {
    if (inputs.empty() || inputs[0].status != StageStatus::ok || !inputs[0].frame.valid()) {
      co_return inputs.empty()
          ? core::NodeOutputs::missing()
          : core::NodeOutputs::status_only(inputs[0].status, inputs[0].error);
    }
    if (token.expired_for_playback()) {
      co_return core::NodeOutputs::skipped();
    }
    const auto* pkt = inputs[0].frame.as<DynamicDecodedPacket>();
    if (pkt == nullptr || !pkt->raw_frame.valid() || pkt->width == 0 || pkt->height == 0) {
      co_return core::NodeOutputs::failed(StageError::execution_failed);
    }

    const auto mid_w = static_cast<std::uint32_t>(
        std::max<long long>(1, static_cast<long long>(std::llround(pkt->width * pkt->sar_scale_x))));
    const auto mid_h = static_cast<std::uint32_t>(
        std::max<long long>(1, static_cast<long long>(std::llround(pkt->height * pkt->sar_scale_y))));
    const bool swap_wh = (pkt->rotation_cw == 90 || pkt->rotation_cw == 270);
    const std::uint32_t out_w = swap_wh ? mid_h : mid_w;
    const std::uint32_t out_h = swap_wh ? mid_w : mid_h;
    const bool needs_transform =
        pkt->rotation_cw != 0 || pkt->flip_horizontal || std::abs(pkt->sar_scale_x - 1.0) > 1e-4 ||
        std::abs(pkt->sar_scale_y - 1.0) > 1e-4;

    hal::IGpuColorProcessor* gpu_cc = impl_->renderer.color_processor();
    const std::optional<hal::PixelFormat> gpu_fmt = hal_pixel_format_from_layout(pkt->layout);
    if (gpu_cc != nullptr && gpu_fmt.has_value() && gpu_cc->supports_input(*gpu_fmt)) {
      hal::ExternalTexture ext;
      ext.native_handle = pkt->raw_frame.payload();
      ext.kind = pkt->kind;
      ext.format = *gpu_fmt;
      ext.width = pkt->width;
      ext.height = pkt->height;
      ext.color = pkt->color;
      ext.owner = pkt->raw_frame;
      auto imported = impl_->renderer.context().import_texture(ext);
      if (!imported) {
        co_return core::NodeOutputs::failed(StageError::execution_failed);
      }
      hal::GpuColorConvertRequest req;
      req.input = std::move(imported.value().frame);
      req.output_width = out_w;
      req.output_height = out_h;
      req.output_format = hal::PixelFormat::bgra8;
      req.output_color = kWorkingColor;
      req.rotation_cw = pkt->rotation_cw;
      req.flip_horizontal = pkt->flip_horizontal;
      auto converted = co_await gpu_cc->convert(req, token);
      if (!converted) {
        co_return core::NodeOutputs::failed(StageError::execution_failed);
      }
      co_return core::NodeOutputs::single(std::move(converted.value().frame));
    }

    // CPU SIMD / 标量归一化兜底（支持 YUV420P / NV12 / YUV422P / YUV444P / BGRA8 / RGBA8）。
    core::BufferHandle dst_h = impl_->cpu_bgra_pool(pkt->width, pkt->height).acquire();
    if (!dst_h.valid()) {
      co_return core::NodeOutputs::failed(StageError::execution_failed);
    }
    auto* dst_storage = dst_h.as<CpuTextureStorage>();
    const auto* src_bytes = static_cast<const std::uint8_t*>(pkt->raw_frame.payload());
    if (pkt->layout == pipeline::PixelLayout::yuv420p ||
        pkt->layout == pipeline::PixelLayout::nv12) {
      const std::size_t y_size = static_cast<std::size_t>(pkt->width) * pkt->height;
      const std::size_t cw = (pkt->width + 1U) / 2U;
      const std::size_t ch = (pkt->height + 1U) / 2U;
      pipeline::simd::YuvToRgbParams p{};
      p.y_plane = src_bytes;
      p.y_stride = pkt->width;
      p.nv12 = (pkt->layout == pipeline::PixelLayout::nv12);
      if (p.nv12) {
        p.u_plane = src_bytes + y_size;
        p.u_stride = cw * 2U;
      } else {
        p.u_plane = src_bytes + y_size;
        p.u_stride = cw;
        p.v_plane = src_bytes + y_size + cw * ch;
        p.v_stride = cw;
      }
      p.dst = dst_storage->pixels.data();
      p.dst_stride = static_cast<std::size_t>(pkt->width) * 4U;
      p.width = pkt->width;
      p.height = pkt->height;
      p.matrix = select_yuv_matrix(pkt->color);
      p.dst_bgra = true;
      pipeline::simd::yuv420_to_rgb32(p);
    } else if (pkt->layout == pipeline::PixelLayout::yuv422p ||
               pkt->layout == pipeline::PixelLayout::yuv444p) {
      convert_planar_yuv_to_bgra_scalar(src_bytes, pkt->width, pkt->height, pkt->layout,
                                        select_yuv_matrix(pkt->color), dst_storage->pixels.data());
    } else if (pkt->layout == pipeline::PixelLayout::bgra8) {
      std::memcpy(dst_storage->pixels.data(), src_bytes, dst_storage->pixels.size());
    } else if (pkt->layout == pipeline::PixelLayout::rgba8) {
      const std::size_t n = static_cast<std::size_t>(pkt->width) * pkt->height;
      for (std::size_t i = 0; i < n; ++i) {
        dst_storage->pixels[i * 4 + 0] = src_bytes[i * 4 + 2];
        dst_storage->pixels[i * 4 + 1] = src_bytes[i * 4 + 1];
        dst_storage->pixels[i * 4 + 2] = src_bytes[i * 4 + 0];
        dst_storage->pixels[i * 4 + 3] = src_bytes[i * 4 + 3];
      }
    } else {
      co_return core::NodeOutputs::failed(StageError::execution_failed);
    }

    core::FrameRef result_frame(std::move(dst_h));
    if (needs_transform) {
      core::BufferHandle xf_h = impl_->cpu_bgra_pool(out_w, out_h).acquire();
      if (!xf_h.valid()) {
        co_return core::NodeOutputs::failed(StageError::execution_failed);
      }
      auto* xf_storage = xf_h.as<CpuTextureStorage>();
      const auto* pre = result_frame.as<CpuTextureStorage>();
      transform_bgra_cpu(pre->pixels.data(), pkt->width, pkt->height, pkt->sar_scale_x,
                         pkt->sar_scale_y, pkt->flip_horizontal, pkt->rotation_cw,
                         xf_storage->pixels.data(), out_w, out_h);
      result_frame = core::FrameRef(std::move(xf_h));
    }

    // 若当前挂载了 GPU 渲染器但输入是 GPU 不直接支持的格式（如 yuv444p），
    // 将 CPU 归一化后的 BGRA8 帧上传为 GPU native_texture，保证后续合成全链路零回读。
    if (gpu_cc != nullptr) {
      const auto* cpu_tex = result_frame.as<CpuTextureStorage>();
      hal::ExternalTexture ext;
      ext.native_handle = cpu_tex->pixels.data();
      ext.kind = hal::TextureKind::cpu_buffer;
      ext.format = hal::PixelFormat::bgra8;
      ext.width = out_w;
      ext.height = out_h;
      ext.color = kWorkingColor;
      ext.owner = result_frame;
      auto imported = impl_->renderer.context().import_texture(ext);
      if (imported) {
        co_return core::NodeOutputs::single(std::move(imported.value().frame));
      }
    }
    co_return core::NodeOutputs::single(std::move(result_frame));
  }

  // ---- 4. TransitionOp (2/3/4 输入交叠转场，GPU 零回读双层 alpha 叠化) ---
  if (const auto* trans = std::get_if<core::TransitionOp>(&node.op)) {
    if (inputs.empty()) {
      co_return core::NodeOutputs::missing();
    }
    if (inputs.size() == 1 || trans->progress <= 0.0F) {
      co_return inputs[0].status == StageStatus::ok
          ? core::NodeOutputs::single(inputs[0].frame)
          : core::NodeOutputs::status_only(inputs[0].status, inputs[0].error);
    }
    if (trans->progress >= 1.0F && inputs.size() >= 2) {
      co_return inputs[1].status == StageStatus::ok
          ? core::NodeOutputs::single(inputs[1].frame)
          : core::NodeOutputs::status_only(inputs[1].status, inputs[1].error);
    }
    if (inputs[0].status != StageStatus::ok || inputs[1].status != StageStatus::ok ||
        !inputs[0].frame.valid() || !inputs[1].frame.valid()) {
      co_return core::NodeOutputs::missing();
    }
    const auto* tex_a = inputs[0].frame.as<hal::GpuTexture>();
    if (tex_a == nullptr || tex_a->width == 0 || tex_a->height == 0) {
      co_return core::NodeOutputs::failed(StageError::execution_failed);
    }
    if (!impl_->ensure_renderer_configured(tex_a->width, tex_a->height).ok()) {
      co_return core::NodeOutputs::failed(StageError::execution_failed);
    }
    // 复用 IRenderer::render() 的双层 source_over（A opacity=1.0, B opacity=progress），
    // 在 Vulkan / Metal 上实现 100% 零回读 GPU 交叠叠化！
    std::array<hal::RenderLayer, 2> layers{};
    layers[0].texture = inputs[0].frame;
    layers[0].transform = transform_matrix(core::LayerTransform{});
    layers[0].opacity = 1.0F;
    layers[0].blend = hal::BlendMode::source_over;
    layers[1].texture = inputs[1].frame;
    layers[1].transform = transform_matrix(core::LayerTransform{});
    layers[1].opacity = std::clamp(trans->progress, 0.0F, 1.0F);
    layers[1].blend = hal::BlendMode::source_over;

    const hal::RenderRequest req{
        .layers = std::span<const hal::RenderLayer>(layers.data(), layers.size()),
        .pts = token.timeline_ts,
        .epoch = token.context.epoch,
    };
    auto rendered = co_await impl_->renderer.render(req, token);
    if (!rendered || !rendered.value().frame.valid()) {
      co_return core::NodeOutputs::failed(StageError::execution_failed);
    }
    co_return core::NodeOutputs::single(std::move(rendered.value().frame));
  }

  // ---- 5. CompositorOp (多轨最终合图) -----------------------------------
  if (const auto* comp = std::get_if<core::CompositorOp>(&node.op)) {
    if (token.expired_for_playback()) {
      co_return core::NodeOutputs::skipped();
    }
    std::vector<hal::RenderLayer> render_layers;
    render_layers.reserve(inputs.size());
    for (std::size_t i = 0; i < inputs.size(); ++i) {
      if (inputs[i].status != StageStatus::ok || !inputs[i].frame.valid()) {
        continue;
      }
      hal::RenderLayer layer;
      layer.texture = inputs[i].frame;
      if (i < comp->layers.size()) {
        layer.transform = transform_matrix(comp->layers[i].transform);
        layer.opacity = static_cast<float>(comp->layers[i].opacity);
      } else {
        layer.transform = transform_matrix(core::LayerTransform{});
        layer.opacity = 1.0F;
      }
      layer.blend = hal::BlendMode::source_over;
      render_layers.push_back(std::move(layer));
    }
    if (render_layers.empty()) {
      co_return core::NodeOutputs::missing();
    }
    if (!impl_->ensure_renderer_configured(comp->canvas_width, comp->canvas_height).ok()) {
      co_return core::NodeOutputs::failed(StageError::execution_failed);
    }
    const hal::RenderRequest req{
        .layers = std::span<const hal::RenderLayer>(render_layers.data(), render_layers.size()),
        .pts = token.timeline_ts,
        .epoch = token.context.epoch,
    };
    auto rendered = co_await impl_->renderer.render(req, token);
    if (!rendered || !rendered.value().frame.valid()) {
      co_return core::NodeOutputs::failed(StageError::execution_failed);
    }
    co_return core::NodeOutputs::single(std::move(rendered.value().frame));
  }

  // ---- 6. EffectOp / MaskApplyOp（直通占位，便于后续插拔具体 Shader）----
  if (!inputs.empty() && inputs[0].status == StageStatus::ok) {
    co_return core::NodeOutputs::single(inputs[0].frame);
  }
  co_return core::NodeOutputs::missing();
}

void RenderGraphEvaluator::prewarm_dry_run(const core::SequenceSpec& spec,
                                           core::Timestamp playhead, int direction,
                                           bool keyframe_scrub_mode, bool include_now_clips) {
  const int dir = direction < 0 ? -1 : 1;
  const core::Timestamp probe_ts =
      dir > 0 ? (playhead + impl_->config.prewarm_lookahead)
              : std::max(core::Timestamp{0}, playhead - impl_->config.prewarm_lookahead);

  const core::RenderPlan now_plan = core::build_render_plan(spec, playhead);
  const core::RenderPlan future_plan = core::build_render_plan(spec, probe_ts);
  const std::vector<core::ClipDecodeOp> now_ops = core::extract_decode_targets(now_plan);
  const std::vector<core::ClipDecodeOp> future_ops = core::extract_decode_targets(future_plan);

  // 建立当前帧活跃片段集合（既保护当前帧热会话不被闲置裁剪，又用于判定同源无交叠硬切可过户复用）。
  std::vector<core::ClipId> active_now_clips;
  active_now_clips.reserve(now_ops.size());
  for (const core::ClipDecodeOp& op : now_ops) {
    active_now_clips.push_back(op.clip_id);
  }

  // 构建片段时间线区间查询表，用于精确区分「同源无交叠硬切（复用过户）」与「同源交叠/跨轨并行（必须独立预热）」。
  std::unordered_map<core::ClipId, std::pair<core::Timestamp, core::Timestamp>> clip_intervals;
  if (spec.timeline != nullptr) {
    clip_intervals.reserve(spec.timeline->clips().size());
    for (const core::Clip& c : spec.timeline->clips()) {
      clip_intervals.emplace(c.id, std::pair{c.timeline_start, core::clip_end(c)});
    }
  }
  auto intervals_overlap = [&](core::ClipId a, core::ClipId b) noexcept -> bool {
    const auto ia = clip_intervals.find(a);
    const auto ib = clip_intervals.find(b);
    if (ia == clip_intervals.end() || ib == clip_intervals.end()) {
      return true;  // 未知区间时保守按交叠处理，避免漏预热。
    }
    return ia->second.first < ib->second.second && ib->second.first < ia->second.second;
  };

  std::vector<bool> donor_claimed(now_ops.size(), false);
  std::vector<pipeline::ClipPrewarmTarget> targets;
  targets.reserve(now_ops.size() + future_ops.size());

  // compile() 初始零阻塞预热模式：先把 playhead 当前帧（如 t=0）的冷片段送入预热队列，
  // 消除首帧冷启动探测延迟，同时不提前打开更远轨道的闲置解码器。
  if (include_now_clips) {
    for (const core::ClipDecodeOp& dec : now_ops) {
      pipeline::ClipPrewarmTarget t;
      t.clip_id = dec.clip_id;
      t.source_id = dec.source_id;
      t.boundary = playhead;
      t.is_overlap_transition = dec.is_overlap_transition;
      targets.push_back(t);
    }
  }

  for (const core::ClipDecodeOp& dec : future_ops) {
    if (std::find(active_now_clips.begin(), active_now_clips.end(), dec.clip_id) !=
        active_now_clips.end()) {
      continue;
    }

    // 同源无交叠硬切复用优化：若当前活跃集合中存在同 SourceId 且时间区间严格不交叠的片段 A，
    // 切点到达时 ClipSessionManager::acquire_active 会零重开原位过户 A 的热解码器给 dec，
    // 无需提前为 dec 多开一份冗余 L1 解码器（显著削减多段剪辑的峰值内存）。
    bool covered_by_same_source_handoff = false;
    if (!dec.is_overlap_transition) {
      for (std::size_t i = 0; i < now_ops.size(); ++i) {
        if (donor_claimed[i]) {
          continue;
        }
        const core::ClipDecodeOp& active_op = now_ops[i];
        if (active_op.source_id == dec.source_id && active_op.clip_id != dec.clip_id &&
            !intervals_overlap(active_op.clip_id, dec.clip_id)) {
          donor_claimed[i] = true;
          covered_by_same_source_handoff = true;
          break;
        }
      }
    }
    if (covered_by_same_source_handoff) {
      continue;
    }

    pipeline::ClipPrewarmTarget t;
    t.clip_id = dec.clip_id;
    t.source_id = dec.source_id;
    t.boundary = probe_ts;
    t.is_overlap_transition = dec.is_overlap_transition;
    targets.push_back(t);
  }

  const auto before_stats = impl_->session_manager.stats();
  impl_->session_manager.sync_window(pipeline::ClipSessionManager::WallClock::now(), playhead, dir,
                                     targets, keyframe_scrub_mode, active_now_clips);
  if (trace_prewarm_enabled()) {
    const auto after_stats = impl_->session_manager.stats();
    if (after_stats.warm_l1_decoders != before_stats.warm_l1_decoders ||
        after_stats.warm_l0_containers != before_stats.warm_l0_containers ||
        after_stats.evictions != before_stats.evictions) {
      std::fprintf(stderr,
                   "[renderplan-prewarm] now=%.3fs probe=%.3fs open=%zu/%zu "
                   "(active=%zu warm_l1=%zu cool=%zu l0=%zu hits=%llu handoffs=%llu)\n",
                   static_cast<double>(playhead.count()) / 1e9,
                   static_cast<double>(probe_ts.count()) / 1e9,
                   after_stats.total_open_decoders(), after_stats.soft_max_decoders,
                   after_stats.active_decoders, after_stats.warm_l1_decoders,
                   after_stats.cooldown_decoders, after_stats.warm_l0_containers,
                   static_cast<unsigned long long>(after_stats.prewarm_hits),
                   static_cast<unsigned long long>(after_stats.same_source_handoffs));
    }
  }
}

void RenderGraphEvaluator::abort_in_flight(bool permanent) noexcept {
  impl_->session_manager.for_each_session(
      [permanent](core::ClipId, core::SourceId, pipeline::ClipSessionState,
                  const std::shared_ptr<pipeline::IClipDecodeSession>& sess) {
        static_cast<RealClipDecodeSession*>(sess.get())->abort_in_flight(permanent);
      });
}

void RenderGraphEvaluator::quiesce(std::uint64_t /*epoch*/, std::chrono::nanoseconds /*target*/) {
  impl_->session_manager.for_each_session(
      [](core::ClipId, core::SourceId, pipeline::ClipSessionState,
         const std::shared_ptr<pipeline::IClipDecodeSession>& sess) {
        static_cast<RealClipDecodeSession*>(sess.get())->quiesce();
      });
}

Status RenderGraphEvaluator::position_sources(const PlayerContent& content, std::uint64_t epoch,
                                              std::chrono::nanoseconds target,
                                              const core::ScrubHint& hint,
                                              bool force_reposition) {
  std::unordered_map<core::ClipId, core::ClipRequest> active_reqs;
  for (const core::ClipRequest& req : core::resolve_clip_requests(content.timeline, target)) {
    if (content.track_kind(req.track) != TrackKind::video) {
      continue;
    }
    active_reqs.emplace(req.clip_id, req);
  }

  Status first_err{};
  impl_->session_manager.for_each_session(
      [&](core::ClipId clip_id, core::SourceId, pipeline::ClipSessionState,
          const std::shared_ptr<pipeline::IClipDecodeSession>& sess) {
        auto* real = static_cast<RealClipDecodeSession*>(sess.get());
        const auto found = active_reqs.find(clip_id);
        if (found != active_reqs.end()) {
          const Status st =
              real->position_for_epoch(epoch, found->second, hint, force_reposition);
          if (!st.ok() && first_err.ok()) {
            first_err = st;
          }
        } else {
          real->set_inactive_epoch(epoch);
        }
      });
  return first_err;
}

Status RenderGraphEvaluator::reset_local(const PlayerContent& content, std::uint64_t epoch,
                                         std::chrono::nanoseconds target) {
  std::unordered_map<core::ClipId, core::ClipRequest> active_reqs;
  for (const core::ClipRequest& req : core::resolve_clip_requests(content.timeline, target)) {
    if (content.track_kind(req.track) != TrackKind::video) {
      continue;
    }
    active_reqs.emplace(req.clip_id, req);
  }
  impl_->session_manager.for_each_session(
      [&](core::ClipId clip_id, core::SourceId, pipeline::ClipSessionState,
          const std::shared_ptr<pipeline::IClipDecodeSession>& sess) {
        if (const auto found = active_reqs.find(clip_id); found != active_reqs.end()) {
          static_cast<RealClipDecodeSession*>(sess.get())
              ->reset_local_for_epoch(epoch, found->second.source_ts);
        }
      });
  return {};
}

void RenderGraphEvaluator::resume(std::uint64_t /*epoch*/) {
  impl_->session_manager.for_each_session(
      [](core::ClipId, core::SourceId, pipeline::ClipSessionState,
         const std::shared_ptr<pipeline::IClipDecodeSession>& sess) {
        static_cast<RealClipDecodeSession*>(sess.get())->resume();
      });
}

std::uint64_t RenderGraphEvaluator::total_reader_seeks() const noexcept {
  std::uint64_t total = 0;
  impl_->session_manager.for_each_session(
      [&total](core::ClipId, core::SourceId, pipeline::ClipSessionState,
               const std::shared_ptr<pipeline::IClipDecodeSession>& sess) {
        total += static_cast<const RealClipDecodeSession*>(sess.get())->reader_seeks();
      });
  return total;
}

std::uint64_t RenderGraphEvaluator::total_decoder_flushes() const noexcept {
  std::uint64_t total = 0;
  impl_->session_manager.for_each_session(
      [&total](core::ClipId, core::SourceId, pipeline::ClipSessionState,
               const std::shared_ptr<pipeline::IClipDecodeSession>& sess) {
        total += static_cast<const RealClipDecodeSession*>(sess.get())->decoder_flushes();
      });
  return total;
}

std::size_t RenderGraphEvaluator::gc_expired() noexcept {
  return impl_->session_manager.gc_expired();
}

void RenderGraphEvaluator::clear_idle() noexcept { impl_->session_manager.clear_idle(); }

void RenderGraphEvaluator::shutdown() noexcept { impl_->shutdown(); }

pipeline::ClipSessionState RenderGraphEvaluator::session_state(
    core::ClipId clip_id) const noexcept {
  return impl_->session_manager.state_of(clip_id);
}

pipeline::ClipSessionStats RenderGraphEvaluator::session_stats() const noexcept {
  return impl_->session_manager.stats();
}

}  // namespace mediaflow::editor
