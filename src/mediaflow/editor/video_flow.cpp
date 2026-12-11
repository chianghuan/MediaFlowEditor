// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#include "mediaflow/editor/video_flow.hpp"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <mutex>
#include <optional>
#include <utility>

#include "mediaflow/core/coroutine/sync_wait.hpp"
#include "mediaflow/core/executor/executor.hpp"
#include "mediaflow/core/runtime/video_flow.hpp"
#include "mediaflow/core/runtime/video_token.hpp"
#include "mediaflow/editor/surface.hpp"
#include "mediaflow/ffmpeg/display_orientation.hpp"
#include "mediaflow/ffmpeg/media_stream_reader.hpp"
#include "mediaflow/ffmpeg/soft_image_decoder.hpp"
#include "mediaflow/ffmpeg/soft_video_decoder.hpp"
#include "mediaflow/pipeline/color_convert_stage.hpp"
#include "mediaflow/pipeline/compositor_stage.hpp"
#include "mediaflow/pipeline/demux_stage.hpp"
#include "mediaflow/pipeline/gpu_color_convert_stage.hpp"
#include "mediaflow/pipeline/image_source_stage.hpp"
#include "mediaflow/pipeline/packet_source.hpp"
#include "mediaflow/pipeline/transform_stage.hpp"
#include "mediaflow/pipeline/upload_stage.hpp"
#include "mediaflow/pipeline/video_decode_stage.hpp"

namespace mediaflow::editor {

// 单轨独占的包源：直接操作该轨道独享的 MediaStreamReader，不再经过跨消费者抢租约的
// SourceGate，消除多轨和音视频之间的游标切换与回退重放开销。
class TrackVideoPacketSource final : public pipeline::IEncodedPacketSource {
 public:
  explicit TrackVideoPacketSource(ffmpeg::MediaStreamReader& reader) : reader_(reader) {}

  core::Expected<pipeline::SourcePacket> next(const pipeline::SourceReadContext& context,
                                              hal::StreamKind kind) override {
    std::lock_guard<std::mutex> lock(mutex_);
    if (context.epoch < epoch_) {
      return core::ErrorCode::cancelled;
    }
    core::Expected<ffmpeg::EncodedPacket> packet = core::sync_wait(reader_.next_packet(kind));
    if (!packet) {
      return packet.error();
    }
    return pipeline::SourcePacket{std::move(packet).value(), false};
  }

  core::Status seek(const pipeline::SourceReadContext& context,
                    std::chrono::nanoseconds timeline_ts) override {
    std::lock_guard<std::mutex> lock(mutex_);
    if (context.epoch < epoch_) {
      return core::ErrorCode::cancelled;
    }
    reader_.set_abort(false);
    return reader_.seek(timeline_ts);
  }

  core::Status flush(const pipeline::SourceReadContext& context) override {
    std::lock_guard<std::mutex> lock(mutex_);
    if (context.epoch < epoch_) {
      return core::ErrorCode::cancelled;
    }
    reader_.set_abort(false);
    return reader_.flush();
  }

  void abort_in_flight() noexcept { reader_.set_abort(true); }

  void clear_abort() noexcept { reader_.set_abort(false); }

  // 同 GOP 前向续解：仅推进代次并解除打断，不移动底层 Reader 游标。
  void adopt_epoch(std::uint64_t epoch) noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    reader_.set_abort(false);
    epoch_ = epoch;
  }

  core::Status reposition(std::uint64_t epoch, std::chrono::nanoseconds target) {
    std::lock_guard<std::mutex> lock(mutex_);
    reader_.set_abort(false);
    if (const core::Status sought = reader_.seek(target); !sought.ok()) {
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

TrackRuntime::TrackRuntime() = default;
TrackRuntime::~TrackRuntime() = default;
TrackRuntime::TrackRuntime(TrackRuntime&&) noexcept = default;
TrackRuntime& TrackRuntime::operator=(TrackRuntime&&) noexcept = default;

namespace {

using core::Status;
using hal::StreamKind;

// 合成后工作空间：BT.709 / SDR、全范围、8-bit RGB 直通。
constexpr hal::ColorInfo kWorkingColor{hal::ColorPrimaries::bt709, hal::TransferFunction::sdr,
                                       hal::MatrixCoefficients::identity, hal::ColorRange::full,
                                       hal::BitDepth::bit8};

// 合并容器色彩与解码首帧 VUI 色彩，并按 ITU/FFmpeg 标准为未标注字段兜底：
// - range 默认 limited（MPEG/TV range）
// - matrix 未标注时按分辨率兜底（HD >= 720p 用 BT.709，SD 用 BT.601）
// - primaries 未标注时跟随 matrix（bt601 → bt601, bt2020_ncl → bt2020, 其余 → bt709）
// - transfer 未标注时默认 SDR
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
  if (out.matrix == hal::MatrixCoefficients::unspecified) {
    out.matrix = (width >= 1280U || height >= 720U) ? hal::MatrixCoefficients::bt709
                                                    : hal::MatrixCoefficients::bt601;
  }
  if (out.primaries == hal::ColorPrimaries::unspecified) {
    if (out.matrix == hal::MatrixCoefficients::bt601) {
      out.primaries = hal::ColorPrimaries::bt601;
    } else if (out.matrix == hal::MatrixCoefficients::bt2020_ncl) {
      out.primaries = hal::ColorPrimaries::bt2020;
    } else {
      out.primaries = hal::ColorPrimaries::bt709;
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

std::vector<std::unique_ptr<hal::IImageDecoder>> create_image_decoders(
    const core::BackendRegistry& registry) {
  std::vector<std::unique_ptr<hal::IImageDecoder>> decoders;
  // 平台原生图片后端优先（Apple ImageIO / Windows WIC / Android AImageDecoder）。
  for (const core::BackendInfo& info : registry.available(core::BackendKind::image_decoder)) {
    core::Expected<std::unique_ptr<core::Backend>> created =
        registry.create(core::BackendKind::image_decoder, info.name);
    if (!created || !created.value()) {
      continue;
    }
    auto* raw = dynamic_cast<hal::IImageDecoder*>(created.value().get());
    if (raw == nullptr) {
      continue;
    }
    created.value().release();
    decoders.emplace_back(raw);
  }
  // 内建 FFmpeg 软解兜底（支持 PNG 含透明通道 / JPEG / WebP / BMP 等）。
  decoders.push_back(std::make_unique<ffmpeg::FFmpegSoftImageDecoder>());
  return decoders;
}

std::optional<pipeline::PixelLayout> pixel_layout_from_decoded(
    hal::DecodedPixelFormat format) noexcept {
  switch (format) {
    case hal::DecodedPixelFormat::yuv420p:
      return pipeline::PixelLayout::yuv420p;
    case hal::DecodedPixelFormat::yuv422p:
      return pipeline::PixelLayout::yuv422p;
    case hal::DecodedPixelFormat::yuv444p:
      return pipeline::PixelLayout::yuv444p;
    case hal::DecodedPixelFormat::nv12:
      return pipeline::PixelLayout::nv12;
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

std::unique_ptr<hal::IVideoDecoder> create_decoder_by_name(const core::BackendRegistry& backends,
                                                           std::string_view name,
                                                           bool probe_single_thread) {
  if (!name.empty()) {
    core::Expected<std::unique_ptr<core::Backend>> created =
        backends.create(core::BackendKind::decoder, name);
    if (created && created.value() != nullptr) {
      if (auto* adapter = dynamic_cast<hal::VideoDecoderBackend*>(created.value().get());
          adapter != nullptr) {
        if (std::unique_ptr<hal::IVideoDecoder> dec = adapter->take_decoder()) {
          return dec;
        }
      }
    }
    return nullptr;
  }
  ffmpeg::SoftDecoderOptions options;
  if (probe_single_thread) {
    options.thread_count = 1;
  }
  return std::make_unique<ffmpeg::FFmpegSoftVideoDecoder>(options);
}

hal::DecoderConfig decoder_config(const TrackRuntime& state, std::uint32_t fps,
                                  bool prefer_platform_buffer) {
  hal::DecoderConfig config;
  config.selected_capabilities.codec =
      state.codec_name.empty() ? std::string_view("h264") : std::string_view(state.codec_name);
  config.selected_capabilities.max_width = 8192;
  config.selected_capabilities.max_height = 8192;
  config.selected_capabilities.max_session_count = 1;
  config.selected_capabilities.supports_adaptive_resolution = true;
  config.width = state.width;
  config.height = state.height;
  config.fps_numerator = fps;
  config.fps_denominator = 1;
  config.output_color = state.source_color;
  config.prefer_platform_buffer = prefer_platform_buffer;
  config.parameter_sets.reserve(state.parameter_sets.size());
  for (const std::vector<std::uint8_t>& set : state.parameter_sets) {
    config.parameter_sets.emplace_back(set);
  }
  return config;
}

// 在 IO 执行器上让出一拍，等待在途预读协程收束。
core::Task<void> yield_io(core::Executor& executor) {
  co_await core::schedule_on(executor);
  co_return;
}

std::chrono::nanoseconds seek_target(const core::ClipRequest& request) noexcept {
  return request.source_ts;
}

bool can_continue_sequentially(TrackRuntime& state, const core::ClipRequest& request,
                               const core::ScrubHint& scrub_hint) noexcept {
  if (request.reversed || state.decode == nullptr || state.reader == nullptr ||
      state.demux == nullptr) {
    state.scrub_planner.reset();
    return false;
  }
  if (state.reader->io_interrupted() || !state.demux->can_continue()) {
    state.scrub_planner.reset();
    return false;
  }
  const pipeline::DecodeCursorSnapshot cur = state.decode->cursor_snapshot();
  if (!cur.active || !cur.can_continue_forward || !cur.has_clip || cur.reversed || cur.exhausted ||
      cur.has_evicted || cur.clip_id != request.clip_id || cur.source != request.source ||
      !cur.last_decoded_pts.has_value()) {
    state.scrub_planner.reset();
    return false;
  }
  const bool keyframe_jump =
      scrub_hint.active && scrub_hint.accuracy == core::SeekAccuracy::keyframe;
  const std::chrono::nanoseconds lower_bound =
      cur.earliest_cached_pts.has_value() ? *cur.earliest_cached_pts : *cur.last_decoded_pts;
  if (request.source_ts < lower_bound) {
    state.scrub_planner.reset();
    return false;
  }
  // 目标落在当前重排缓冲覆盖区间内（[earliest_cached_pts, last_decoded_pts]）：
  // 帧已在缓冲中，非强制关键帧跳转时直接命中。
  if (!keyframe_jump && request.source_ts <= *cur.last_decoded_pts) {
    return true;
  }

  // 委托 ScrubPlanner 结合容器关键帧索引判定：同 GOP 任意前向距离或跨 GOP 短距离（≤ max_forward_frames）
  // 均走免 seek / 免 flush 顺序续解；keyframe 精度或远距离跨 GOP 则跳转最近关键帧。
  state.scrub_planner.mark_decoded(*cur.last_decoded_pts);
  core::VideoToken plan_token;
  plan_token.scrub = scrub_hint;
  if (!plan_token.scrub.active) {
    plan_token.scrub.direction = (request.source_ts >= *cur.last_decoded_pts) ? 1 : -1;
  }
  const core::KeyframeIndex& kf = state.reader->video_keyframes();
  const pipeline::ScrubPlan plan = state.scrub_planner.plan(plan_token, request.source_ts, kf);
  return plan.mode == pipeline::ScrubSeekMode::sequential && !plan.flush;
}

}  // namespace

VideoFlow::VideoFlow(EditorRuntime& runtime, hal::IRenderer& renderer,
                     core::IFramePresenter* preview_presenter,
                     pipeline::SessionClass session_class)
    : runtime_(runtime),
      renderer_(renderer),
      preview_presenter_(preview_presenter),
      session_class_(session_class),
      compiler_(std::make_unique<core::VideoFlowCompiler>(
          [this](core::VideoFlowBuilder& builder, core::TrackId track) -> core::VideoStage* {
            return create_chain(builder, track);
          },
          [this](core::VideoFlowBuilder& builder,
                 const std::vector<core::TrackId>& tracks) -> core::VideoStage* {
            return create_compositor(builder, tracks);
          },
          preview_presenter_ != nullptr
              ? core::VideoFlowCompiler::SinkFactory(
                    [this](core::VideoFlowBuilder& builder,
                           core::VideoStage& compositor) -> core::VideoStage* {
                      return create_sink(builder, compositor);
                    })
              : core::VideoFlowCompiler::SinkFactory{})) {}

VideoFlow::VideoFlow(EditorRuntime& runtime, VideoSurface& surface)
    : VideoFlow(runtime, surface.renderer(), &surface) {}

VideoFlow::~VideoFlow() { shutdown(); }

core::Status VideoFlow::attach_preview_sink(core::IFramePresenter& presenter) {
  if (!compiler_) {
    return core::ErrorCode::not_ready;
  }
  if (sink_ != nullptr) {
    sink_->abort();
  }
  preview_presenter_ = &presenter;
  sink_ = nullptr;
  export_sink_ = nullptr;
  const core::FlowError err = compiler_->replace_sink(
      [this](core::VideoFlowBuilder& builder, core::VideoStage& compositor) -> core::VideoStage* {
        return create_sink(builder, compositor);
      });
  if (err != core::FlowError::none) {
    return core::ErrorCode::invalid_argument;
  }
  sink_ = static_cast<core::PreviewSinkStage*>(compiler_->sink());
  compiler_->flow().set_metrics(runtime_.metrics);
  return {};
}

core::Status VideoFlow::attach_export_sink(
    core::IFrameCommitter& committer,
    core::ExportSinkStage::TransparentFrameFactory transparent_frame) {
  if (!compiler_) {
    return core::ErrorCode::not_ready;
  }
  if (sink_ != nullptr) {
    sink_->abort();
  }
  preview_presenter_ = nullptr;
  sink_ = nullptr;
  export_sink_ = nullptr;
  const core::FlowError err = compiler_->replace_sink(
      [this, &committer, factory = std::move(transparent_frame)](
          core::VideoFlowBuilder& builder, core::VideoStage&) mutable -> core::VideoStage* {
        return &builder.add_stage<core::ExportSinkStage>(
            "editor.export_sink", runtime_.present, committer, core::TokenId{0},
            std::chrono::nanoseconds::zero(), false, std::move(factory));
      });
  if (err != core::FlowError::none) {
    return core::ErrorCode::invalid_argument;
  }
  export_sink_ = static_cast<core::ExportSinkStage*>(compiler_->sink());
  compiler_->flow().set_metrics(runtime_.metrics);
  return {};
}

void VideoFlow::detach_sink() noexcept {
  if (sink_ != nullptr) {
    sink_->abort();
  }
  preview_presenter_ = nullptr;
  sink_ = nullptr;
  export_sink_ = nullptr;
  if (compiler_) {
    static_cast<void>(compiler_->replace_sink({}));
  }
}

void VideoFlow::abort_in_flight(bool permanent) noexcept {
  if (permanent && sink_ != nullptr) {
    sink_->abort();
  }
  for (auto& [track, state] : tracks_) {
    if (state.packets != nullptr) {
      state.packets->abort_in_flight();
    }
    if (state.demux != nullptr) {
      state.demux->abort(/*preserve_cache=*/!permanent);
    }
  }
}

std::uint64_t VideoFlow::total_reader_seeks() const noexcept {
  std::uint64_t total = 0;
  for (const auto& [track, state] : tracks_) {
    if (state.reader != nullptr) {
      total += state.reader->stats().seek_count;
    }
  }
  return total;
}

std::uint64_t VideoFlow::total_decoder_flushes() const noexcept {
  std::uint64_t total = 0;
  for (const auto& [track, state] : tracks_) {
    if (state.decode != nullptr) {
      total += state.decode->flush_count();
    }
  }
  return total;
}

void VideoFlow::shutdown() noexcept {
  if (sink_ != nullptr) {
    sink_->abort();
  }
  sink_ = nullptr;
  export_sink_ = nullptr;
  preview_presenter_ = nullptr;
  for (auto& [track, state] : tracks_) {
    state.decode = nullptr;
    state.continued_epoch = 0;
  }
  compiler_.reset();

  std::vector<core::TrackId> prefetch_tracks;
  for (auto& [track, state] : tracks_) {
    if (state.packets != nullptr) {
      state.packets->abort_in_flight();
    }
    if (state.demux != nullptr) {
      prefetch_tracks.push_back(track);
      state.demux.reset();
    }
  }
  for (core::TrackId track : prefetch_tracks) {
    // PacketPrefetcher 析构只作废结果；每轨串行 IO 屏障保证在途读不再访问独占 Reader。
    core::sync_wait(yield_io(runtime_.track_io_executor(track)));
  }
  tracks_.clear();
}

core::VideoFlowUpdateResult VideoFlow::compile(const PlayerContent& content) {
  content_snapshot_ = content;
  const core::Timeline video_timeline = content.video_timeline();
  core::VideoFlowUpdateResult result = compiler_->compile(video_timeline);
  for (auto& [track, state] : tracks_) {
    if (std::find(result.tracks.begin(), result.tracks.end(), track) == result.tracks.end()) {
      state.decode = nullptr;
      state.continued_epoch = 0;
    }
  }
  if (preview_presenter_ != nullptr) {
    sink_ = static_cast<core::PreviewSinkStage*>(compiler_->sink());
    export_sink_ = nullptr;
  } else if (export_sink_ != nullptr) {
    export_sink_ = static_cast<core::ExportSinkStage*>(compiler_->sink());
    sink_ = nullptr;
  } else {
    sink_ = nullptr;
    export_sink_ = nullptr;
  }
  compiler_->flow().set_metrics(runtime_.metrics);
  return result;
}

void VideoFlow::quiesce(std::uint64_t /*epoch*/, std::chrono::nanoseconds /*target*/) {
  for (auto& [track, state] : tracks_) {
    state.continued_epoch = 0;
    if (state.demux != nullptr) {
      // 软停预读器并保留已缓存包，待 position_sources 根据关键帧索引判定是否同 GOP 续解。
      state.demux->abort(/*preserve_cache=*/true);
    }
  }
}

core::Status VideoFlow::reset_local(std::uint64_t epoch, std::chrono::nanoseconds target) {
  std::vector<core::TrackId> handled;
  for (const core::ClipRequest& request :
       core::resolve_clip_requests(content_snapshot_.timeline, target)) {
    if (content_snapshot_.track_kind(request.track) != TrackKind::video) {
      continue;
    }
    if (std::find(handled.begin(), handled.end(), request.track) != handled.end()) {
      continue;
    }
    auto found = tracks_.find(request.track);
    if (found == tracks_.end() || found->second.demux == nullptr) {
      continue;
    }
    handled.push_back(request.track);
    if (found->second.continued_epoch == epoch) {
      found->second.demux->continue_after_epoch(epoch, seek_target(request));
    } else {
      found->second.demux->reset_after_reposition(epoch, seek_target(request));
    }
  }
  return {};
}

void VideoFlow::resume(std::uint64_t /*epoch*/) {
  for (auto& [track, state] : tracks_) {
    if (state.packets != nullptr) {
      state.packets->clear_abort();
    }
    if (state.demux != nullptr) {
      state.demux->clear_abort();
    }
  }
}

core::Status VideoFlow::position_sources(std::uint64_t epoch, std::chrono::nanoseconds target,
                                         bool force_reposition) {
  const core::ScrubHint active_hint = std::exchange(scrub_hint_, core::ScrubHint{});
  std::vector<core::TrackId> active_tracks;
  // 每条活动视频轨定位自己独占的 Reader，即使多轨引用同一文件的不同时间点也互不覆盖。
  for (const core::ClipRequest& request :
       core::resolve_clip_requests(content_snapshot_.timeline, target)) {
    if (content_snapshot_.track_kind(request.track) != TrackKind::video) {
      continue;
    }
    if (std::find(active_tracks.begin(), active_tracks.end(), request.track) !=
        active_tracks.end()) {
      continue;
    }
    auto found = tracks_.find(request.track);
    if (found == tracks_.end() || found->second.packets == nullptr) {
      continue;
    }
    active_tracks.push_back(request.track);
    TrackRuntime& state = found->second;

    if (state.demux != nullptr) {
      state.demux->abort(/*preserve_cache=*/true);
      if (state.demux->in_flight() > 0) {
        core::sync_wait(yield_io(runtime_.track_io_executor(request.track)));
      }
    }

    if (!force_reposition && can_continue_sequentially(state, request, active_hint)) {
      state.continued_epoch = epoch;
      state.packets->adopt_epoch(epoch);
      continue;
    }

    state.scrub_planner.reset();
    state.continued_epoch = 0;
    state.packets->abort_in_flight();
    if (state.demux != nullptr) {
      state.demux->set_epoch(epoch);
      if (state.demux->in_flight() > 0) {
        core::sync_wait(yield_io(runtime_.track_io_executor(request.track)));
      }
    }
    if (const core::Status positioned = state.packets->reposition(epoch, seek_target(request));
        !positioned.ok()) {
      return positioned;
    }
  }

  for (auto& [track, state] : tracks_) {
    if (std::find(active_tracks.begin(), active_tracks.end(), track) != active_tracks.end()) {
      continue;
    }
    state.continued_epoch = 0;
    if (state.demux != nullptr) {
      state.demux->set_epoch(epoch);
    }
  }
  return {};
}

Status VideoFlow::prepare_track(TrackRuntime& runtime, core::TrackId track, core::SourceId source,
                                const SourceEntry& entry) {
  ffmpeg::ReaderOptions options;
  options.subscribed_kinds = 1U << static_cast<unsigned>(StreamKind::video);
  auto reader = std::make_unique<ffmpeg::MediaStreamReader>(options);
  core::Expected<ffmpeg::ContainerInfo> opened = reader->open(entry.path);
  if (!opened) {
    return opened.error();
  }

  const ffmpeg::StreamInfo* video = nullptr;
  for (const ffmpeg::StreamInfo& stream : opened.value().streams) {
    if (stream.kind == StreamKind::video) {
      video = &stream;
      break;
    }
  }
  if (video == nullptr) {
    return core::ErrorCode::container_open_failed;
  }

  runtime.source = source;
  runtime.width = video->video.width;
  runtime.height = video->video.height;
  runtime.rotation_cw = video->video.rotation_cw;
  runtime.flip_horizontal = video->video.flip_horizontal;
  runtime.sar_num = video->video.sar_num;
  runtime.sar_den = video->video.sar_den;
  runtime.codec_name = video->video.codec_name;
  // 先以容器色彩元数据配置解码器（保留 unspecified 以便首帧 VUI 补全）。
  runtime.source_color = video->video.color;
  runtime.parameter_sets.clear();
  runtime.parameter_sets.reserve(video->video.parameter_sets.size());
  for (const std::span<const std::uint8_t> set : video->video.parameter_sets) {
    runtime.parameter_sets.emplace_back(set.begin(), set.end());
  }

  // 按能力工厂优先尝试已注册的平台硬解（如 Apple VideoToolbox），失败自动回落 FFmpeg 软解。
  std::vector<std::string> candidates;
  for (const core::BackendInfo& info : runtime_.backends.available(core::BackendKind::decoder)) {
    candidates.push_back(info.name);
  }
  candidates.emplace_back();  // 空串代表内建 FFmpeg 软解兜底

  Status last_error = core::ErrorCode::decode_failed;
  bool probed = false;
  for (const std::string& candidate : candidates) {
    std::unique_ptr<hal::IVideoDecoder> decoder =
        create_decoder_by_name(runtime_.backends, candidate, /*probe_single_thread=*/true);
    if (!decoder) {
      continue;
    }
    const Status configured = decoder->configure(
        decoder_config(runtime, runtime_.clock.fps_numerator(),
                       renderer_.color_processor() != nullptr));
    if (!configured.ok()) {
      last_error = configured;
      continue;
    }
    if (const Status rewound = reader->seek(std::chrono::nanoseconds::zero()); !rewound.ok()) {
      return rewound;
    }

    core::VideoToken token;
    std::optional<hal::DecodedFrame> first_frame;
    Status probe_status{};
    for (std::size_t attempt = 0; attempt < 4096 && !first_frame.has_value(); ++attempt) {
      core::Expected<ffmpeg::EncodedPacket> packet =
          core::sync_wait(reader->next_packet(StreamKind::video));
      if (!packet) {
        if (packet.error() == core::ErrorCode::container_eof) {
          static_cast<void>(decoder->signal_end_of_stream());
          core::Expected<hal::DecodedFrame> drained = core::sync_wait(decoder->retrieve(token));
          if (drained && drained.value().frame.valid()) {
            first_frame = std::move(drained.value());
            break;
          }
        }
        probe_status = packet.error();
        break;
      }
      if (const Status submitted = decoder->submit_packet(packet.value()); !submitted.ok()) {
        probe_status = submitted;
        break;
      }
      core::Expected<hal::DecodedFrame> frame = core::sync_wait(decoder->retrieve(token));
      if (frame) {
        if (frame.value().frame.valid()) {
          first_frame = std::move(frame.value());
        }
      } else if (frame.error() != core::ErrorCode::not_ready) {
        probe_status = frame.error();
        break;
      }
    }

    if (!first_frame.has_value()) {
      last_error = probe_status.ok() ? Status(core::ErrorCode::decode_failed) : probe_status;
      continue;
    }
    const std::optional<pipeline::PixelLayout> mapped =
        pixel_layout_from_decoded(first_frame->pixel_format);
    if (!mapped || first_frame->width == 0 || first_frame->height == 0) {
      last_error = core::ErrorCode::unsupported_format;
      continue;
    }

    runtime.decoder_backend = candidate;
    runtime.decoded_width = first_frame->width;
    runtime.decoded_height = first_frame->height;
    runtime.pixel_layout = *mapped;
    runtime.decoded_texture_kind = first_frame->texture_kind;
    runtime.source_color =
        resolve_source_color(video->video.color, first_frame->color, first_frame->width,
                             first_frame->height);
    probed = true;
    break;
  }

  if (!probed) {
    return last_error;
  }

  if (const Status rewound = reader->seek(std::chrono::nanoseconds::zero()); !rewound.ok()) {
    return rewound;
  }
  (void)track;
  runtime.reader = std::move(reader);
  runtime.packets = std::make_unique<TrackVideoPacketSource>(*runtime.reader);
  return {};
}

core::VideoStage* VideoFlow::create_chain(core::VideoFlowBuilder& builder, core::TrackId track) {
  const core::Clip* clip = nullptr;
  bool any_clip = false;
  bool all_images = true;
  std::unordered_map<core::SourceId, std::string> image_paths;
  for (const core::Clip& candidate : content_snapshot_.timeline.clips()) {
    if (candidate.offline || candidate.track != track) {
      continue;
    }
    any_clip = true;
    if (!candidate.is_image) {
      all_images = false;
    } else if (const auto it = content_snapshot_.sources.find(candidate.source);
               it != content_snapshot_.sources.end()) {
      image_paths.emplace(candidate.source, it->second.path);
    }
    if (clip == nullptr || candidate.timeline_start < clip->timeline_start) {
      clip = &candidate;
    }
  }
  if (!any_clip || clip == nullptr) {
    return nullptr;
  }

  // 静态图片轨：跳过 Demux/VideoDecode/ColorConvert/Upload，由 ImageSourceStage 单次解码并缓存纹理。
  if (all_images) {
    if (auto it = tracks_.find(track); it != tracks_.end()) {
      it->second.decode = nullptr;
      it->second.continued_epoch = 0;
    }
    if (image_paths.empty()) {
      return nullptr;
    }
    hal::ImageDecodeOptions decode_options;
    decode_options.max_width = std::max<std::uint32_t>(content_snapshot_.canvas_width * 2U, 4096U);
    decode_options.max_height =
        std::max<std::uint32_t>(content_snapshot_.canvas_height * 2U, 4096U);
    const std::string name = "track." + std::to_string(track);
    return &builder.add_stage<pipeline::ImageSourceStage>(
        name + ".image", runtime_.render, renderer_.context(),
        create_image_decoders(runtime_.backends), std::move(image_paths), decode_options);
  }

  const auto source = content_snapshot_.sources.find(clip->source);
  if (source == content_snapshot_.sources.end()) {
    return nullptr;
  }

  // 先申请解码会话预算租约（playback/transition 必发：先抢占预热，仍满则超发并如实记账；
  // prewarm/thumbnail 严格受预算封顶）。租约交由 VideoDecodeStage RAII 持有，
  // 随删轨重编译或停播拆图自动归还。
  pipeline::DecodeSessionBudget::Lease session_lease;
  if (runtime_.decode_budget != nullptr) {
    const bool allow_overshoot = session_class_ == pipeline::SessionClass::playback ||
                                 session_class_ == pipeline::SessionClass::overlap_transition;
    core::Expected<pipeline::DecodeSessionBudget::Lease> acquired =
        runtime_.decode_budget->acquire(session_class_, allow_overshoot);
    if (!acquired) {
      return nullptr;
    }
    session_lease = std::move(acquired.value());
  }

  TrackRuntime& state = tracks_[track];
  if (state.reader == nullptr) {
    if (const Status prepared = prepare_track(state, track, clip->source, source->second);
        !prepared.ok()) {
      tracks_.erase(track);
      return nullptr;
    }
  }

  if (state.demux == nullptr) {
    std::optional<std::chrono::nanoseconds> range_hi;
    for (const core::Clip& candidate : content_snapshot_.timeline.clips()) {
      if (candidate.offline || candidate.track != track || candidate.source != clip->source) {
        continue;
      }
      auto hi = std::max(candidate.source_in, candidate.source_out);
      if (!range_hi.has_value() || hi > *range_hi) range_hi = hi;
    }

    pipeline::DemuxStage::Config demux_config;
    demux_config.consumer = static_cast<std::uint64_t>(track);
    if (range_hi.has_value()) {
      demux_config.range.start = std::chrono::nanoseconds::zero();
      demux_config.range.end = *range_hi;
    }
    state.demux = std::make_unique<pipeline::DemuxStage>(
        *state.packets, runtime_.track_io_executor(track), runtime_.track_executor(track),
        demux_config);
  }

  pipeline::VideoDecodeConfig decode_config;
  decode_config.decoder = decoder_config(state, runtime_.clock.fps_numerator(),
                                         renderer_.color_processor() != nullptr);

  pipeline::ColorConvertConfig color_config;
  color_config.input = pipeline::VideoFrameFormat{state.pixel_layout, state.decoded_width,
                                                  state.decoded_height, state.source_color};
  // 直接输出 BGRA8 与桌面合成/上屏原生布局一致，消除合成阶段每像素 R/B 交换开销。
  color_config.output = pipeline::VideoFrameFormat{pipeline::PixelLayout::bgra8,
                                                   state.decoded_width, state.decoded_height,
                                                   kWorkingColor};

  const ffmpeg::DisplayGeometry display_geo = ffmpeg::compute_display_geometry(
      state.decoded_width, state.decoded_height, state.sar_num, state.sar_den,
      ffmpeg::DisplayOrientation{state.rotation_cw, state.flip_horizontal});
  const bool needs_transform = display_geo.needs_transform();

  pipeline::TransformConfig transform_config;
  std::uint32_t upload_width = state.decoded_width;
  std::uint32_t upload_height = state.decoded_height;
  if (needs_transform) {
    // 严格按标准顺序「SAR 缩放 → 水平翻转 → 顺时针旋转」把源帧归一化到展示坐标系。
    transform_config.frame = color_config.output;
    transform_config.scale_x = display_geo.sar_scale_x;
    transform_config.scale_y = display_geo.sar_scale_y;
    transform_config.flip_horizontal = display_geo.orientation.flip_horizontal;
    transform_config.rotation_degrees = display_geo.orientation.rotation_cw;
    upload_width = transform_config.output_width();
    upload_height = transform_config.output_height();
  }

  pipeline::UploadConfig upload_config;
  upload_config.texture = hal::TextureDescriptor{hal::TextureKind::cpu_buffer,
                                                 hal::PixelFormat::bgra8,
                                                 upload_width, upload_height};
  upload_config.color = kWorkingColor;
  upload_config.input_kind = hal::TextureKind::cpu_buffer;

  const std::string name = "track." + std::to_string(track);
  core::SerialExecutor& decode_executor = runtime_.track_executor(track);
  auto& demux = *state.demux;
  std::unique_ptr<hal::IVideoDecoder> track_decoder =
      create_decoder_by_name(runtime_.backends, state.decoder_backend, /*probe_single_thread=*/false);
  if (!track_decoder) {
    track_decoder = std::make_unique<ffmpeg::FFmpegSoftVideoDecoder>();
  }
  auto& decode = builder.add_stage<pipeline::VideoDecodeStage>(
      name + ".decode", decode_executor, std::move(track_decoder), demux, std::move(decode_config),
      std::move(session_lease));
  state.decode = &decode;
  state.continued_epoch = 0;

  // 若渲染器提供单轨 GPU 色彩处理器且支持当前解码格式，走单轨 GPU 链路：
  //   VideoDecode → UploadStage(native_texture) → GpuColorConvertStage(色转+朝向归一化)
  // 否则回落跨平台 CPU SIMD 链路：
  //   VideoDecode → ColorConvertStage(SIMD) → [TransformStage] → UploadStage(cpu_buffer)
  hal::IGpuColorProcessor* gpu_color = renderer_.color_processor();
  const std::optional<hal::PixelFormat> gpu_in_fmt =
      hal_pixel_format_from_layout(state.pixel_layout);
  if (gpu_color != nullptr && gpu_in_fmt.has_value() && gpu_color->supports_input(*gpu_in_fmt)) {
    core::Executor& gpu_exec = renderer_.context().executor();
    pipeline::UploadConfig gpu_upload;
    gpu_upload.texture = hal::TextureDescriptor{hal::TextureKind::native_texture, *gpu_in_fmt,
                                                state.decoded_width, state.decoded_height};
    gpu_upload.color = state.source_color;
    gpu_upload.input_kind = state.decoded_texture_kind;
    auto& upload = builder.add_stage<pipeline::UploadStage>(
        name + ".upload", gpu_exec, renderer_.context(), std::move(gpu_upload));

    pipeline::GpuColorConvertConfig gpu_cc;
    gpu_cc.output_width = upload_width;
    gpu_cc.output_height = upload_height;
    gpu_cc.output_format = hal::PixelFormat::bgra8;
    gpu_cc.output_color = kWorkingColor;
    gpu_cc.rotation_cw = display_geo.orientation.rotation_cw;
    gpu_cc.flip_horizontal = display_geo.orientation.flip_horizontal;
    auto& color = builder.add_stage<pipeline::GpuColorConvertStage>(
        name + ".gpu_color", gpu_exec, *gpu_color, std::move(gpu_cc));

    if (builder.connect(decode, upload) != core::FlowError::none ||
        builder.connect(upload, color) != core::FlowError::none) {
      return nullptr;
    }
    return &color;
  }

  // ColorConvertStage 无共享可变状态（仅线程安全缓冲池），直接挂线程池实现多轨与多帧并行色转。
  auto& color = builder.add_stage<pipeline::ColorConvertStage>(name + ".color", runtime_.pool,
                                                               std::move(color_config));
  auto& upload = builder.add_stage<pipeline::UploadStage>(
      name + ".upload", runtime_.render, renderer_.context(), std::move(upload_config));

  if (builder.connect(decode, color) != core::FlowError::none) {
    return nullptr;
  }
  if (needs_transform) {
    auto& transform = builder.add_stage<pipeline::TransformStage>(
        name + ".transform", runtime_.pool, transform_config);
    if (builder.connect(color, transform) != core::FlowError::none ||
        builder.connect(transform, upload) != core::FlowError::none) {
      return nullptr;
    }
  } else if (builder.connect(color, upload) != core::FlowError::none) {
    return nullptr;
  }
  return &upload;
}

core::VideoStage* VideoFlow::create_compositor(core::VideoFlowBuilder& builder,
                                               const std::vector<core::TrackId>& tracks) {
  const bool use_gpu_native =
      renderer_.color_processor() != nullptr && preview_presenter_ != nullptr;
  pipeline::CompositorConfig config;
  config.renderer.output = hal::TextureDescriptor{
      use_gpu_native ? hal::TextureKind::native_texture : hal::TextureKind::cpu_buffer,
      hal::PixelFormat::bgra8, content_snapshot_.canvas_width, content_snapshot_.canvas_height};
  config.renderer.output_color = kWorkingColor;
  core::Executor& comp_exec =
      use_gpu_native ? static_cast<core::Executor&>(renderer_.context().executor())
                     : static_cast<core::Executor&>(runtime_.render);
  return &builder.add_stage<pipeline::CompositorStage>(
      "editor.compositor", comp_exec, tracks, renderer_, config,
      core::TrackFallbackConfig{}, &runtime_.params);
}

core::VideoStage* VideoFlow::create_sink(core::VideoFlowBuilder& builder,
                                         core::VideoStage& compositor) {
  (void)compositor;
  if (preview_presenter_ == nullptr) {
    return nullptr;
  }
  return &builder.add_stage<core::PreviewSinkStage>(
      "editor.sink", runtime_.present, *preview_presenter_, core::PreviewSinkStage::NowFn{},
      &runtime_.present_timer);
}

}  // namespace mediaflow::editor
