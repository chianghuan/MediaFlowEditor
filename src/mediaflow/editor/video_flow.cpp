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
#include "mediaflow/ffmpeg/multi_stream_reader.hpp"
#include "mediaflow/ffmpeg/soft_video_decoder.hpp"
#include "mediaflow/pipeline/color_convert_stage.hpp"
#include "mediaflow/pipeline/compositor_stage.hpp"
#include "mediaflow/pipeline/demux_stage.hpp"
#include "mediaflow/pipeline/packet_source.hpp"
#include "mediaflow/pipeline/upload_stage.hpp"
#include "mediaflow/pipeline/video_decode_stage.hpp"

namespace mediaflow::editor {

// 单轨独占的包源：直接操作该轨道独享的 MultiStreamReader，不再经过跨消费者抢租约的
// SourceGate，消除多轨和音视频之间的游标切换与回退重放开销。
class TrackVideoPacketSource final : public pipeline::IEncodedPacketSource {
 public:
  explicit TrackVideoPacketSource(ffmpeg::MultiStreamReader& reader) : reader_(reader) {}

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
  ffmpeg::MultiStreamReader& reader_;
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

// 源色彩：草稿模型不携带码流色彩元数据，预览路径按 BT.709 / SDR / 有限范围处理。
constexpr hal::ColorInfo kSourceColor{hal::ColorPrimaries::bt709, hal::TransferFunction::sdr,
                                      hal::MatrixCoefficients::bt709, hal::ColorRange::limited,
                                      hal::BitDepth::bit8};

// 合成后工作空间：RGBA8、全范围、不做矩阵变换。
constexpr hal::ColorInfo kWorkingColor{hal::ColorPrimaries::bt709, hal::TransferFunction::sdr,
                                       hal::MatrixCoefficients::identity, hal::ColorRange::full,
                                       hal::BitDepth::bit8};

std::optional<pipeline::PixelLayout> pixel_layout(ffmpeg::YuvFormat format) noexcept {
  switch (format) {
    case ffmpeg::YuvFormat::yuv420p:
      return pipeline::PixelLayout::yuv420p;
    case ffmpeg::YuvFormat::yuv422p:
      return pipeline::PixelLayout::yuv422p;
    case ffmpeg::YuvFormat::yuv444p:
      return pipeline::PixelLayout::yuv444p;
    case ffmpeg::YuvFormat::nv12:
      return pipeline::PixelLayout::nv12;
    case ffmpeg::YuvFormat::yuv420p10le:
      return std::nullopt;
  }
  return std::nullopt;
}

hal::DecoderConfig decoder_config(const TrackRuntime& state, std::uint32_t fps) {
  hal::DecoderConfig config;
  const ffmpeg::FFmpegSoftVideoDecoder probe;
  config.selected_capabilities = probe.query_capabilities();
  config.width = state.width;
  config.height = state.height;
  config.fps_numerator = fps;
  config.fps_denominator = 1;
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

}  // namespace

VideoFlow::VideoFlow(EditorRuntime& runtime, VideoSurface& surface)
    : runtime_(runtime),
      surface_(surface),
      compiler_(std::make_unique<core::VideoFlowCompiler>(
          [this](core::VideoFlowBuilder& builder, core::TrackId track) -> core::VideoStage* {
            return create_chain(builder, track);
          },
          [this](core::VideoFlowBuilder& builder,
                 const std::vector<core::TrackId>& tracks) -> core::VideoStage* {
            return create_compositor(builder, tracks);
          },
          [this](core::VideoFlowBuilder& builder, core::VideoStage& compositor) -> core::VideoStage* {
            return create_sink(builder, compositor);
          })) {}

VideoFlow::~VideoFlow() { shutdown(); }

void VideoFlow::abort_in_flight(bool permanent) noexcept {
  if (permanent && sink_ != nullptr) {
    sink_->abort();
  }
  for (auto& [track, state] : tracks_) {
    if (state.packets != nullptr) {
      state.packets->abort_in_flight();
    }
    if (state.demux != nullptr) {
      state.demux->abort();
    }
  }
}

void VideoFlow::shutdown() noexcept {
  if (sink_ != nullptr) {
    sink_->abort();
  }
  sink_ = nullptr;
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
  sink_ = static_cast<core::PreviewSinkStage*>(compiler_->sink());
  compiler_->flow().set_metrics(runtime_.metrics);
  return result;
}

void VideoFlow::quiesce(std::uint64_t epoch, std::chrono::nanoseconds /*target*/) {
  for (auto& [track, state] : tracks_) {
    if (state.demux != nullptr) {
      state.demux->set_epoch(epoch);
    }
  }
}

core::Status VideoFlow::reset_local(std::uint64_t epoch, std::chrono::nanoseconds target) {
  for (const core::ClipRequest& request :
       core::resolve_clip_requests(content_snapshot_.timeline, target)) {
    if (content_snapshot_.track_kind(request.track) != TrackKind::video) {
      continue;
    }
    auto found = tracks_.find(request.track);
    if (found == tracks_.end() || found->second.demux == nullptr) {
      continue;
    }
    found->second.demux->reset_after_reposition(epoch, seek_target(request));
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

core::Status VideoFlow::position_sources(std::uint64_t epoch, std::chrono::nanoseconds target) {
  // 每条活动视频轨定位自己独占的 Reader，即使多轨引用同一文件的不同时间点也互不覆盖。
  for (const core::ClipRequest& request :
       core::resolve_clip_requests(content_snapshot_.timeline, target)) {
    if (content_snapshot_.track_kind(request.track) != TrackKind::video) {
      continue;
    }
    auto found = tracks_.find(request.track);
    if (found == tracks_.end() || found->second.packets == nullptr) {
      continue;
    }
    found->second.packets->abort_in_flight();
    if (const core::Status positioned =
            found->second.packets->reposition(epoch, seek_target(request));
        !positioned.ok()) {
      return positioned;
    }
  }
  return {};
}

Status VideoFlow::prepare_track(TrackRuntime& runtime, core::TrackId track, core::SourceId source,
                                const SourceEntry& entry) {
  ffmpeg::ReaderOptions options;
  options.subscribed_kinds = 1U << static_cast<unsigned>(StreamKind::video);
  auto reader = std::make_unique<ffmpeg::MultiStreamReader>(options);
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
  runtime.codec_name = video->video.codec_name;
  runtime.parameter_sets.clear();
  runtime.parameter_sets.reserve(video->video.parameter_sets.size());
  for (const std::span<const std::uint8_t> set : video->video.parameter_sets) {
    runtime.parameter_sets.emplace_back(set.begin(), set.end());
  }

  // 探测首帧布局：解码输出的像素排布由解码器决定。首帧探测只需单线程，避免无谓拉起线程池。
  ffmpeg::SoftDecoderOptions probe_options;
  probe_options.thread_count = 1;
  ffmpeg::FFmpegSoftVideoDecoder decoder(probe_options);
  if (const Status configured =
          decoder.configure(decoder_config(runtime, runtime_.clock.fps_numerator()));
      !configured.ok()) {
    return configured;
  }

  core::VideoToken token;
  if (const Status rewound = reader->seek(std::chrono::nanoseconds::zero()); !rewound.ok()) {
    return rewound;
  }
  bool decoded = false;
  for (std::size_t attempt = 0; attempt < 4096 && !decoded; ++attempt) {
    core::Expected<ffmpeg::EncodedPacket> packet =
        core::sync_wait(reader->next_packet(StreamKind::video));
    if (!packet) {
      if (packet.error() == core::ErrorCode::container_eof) {
        static_cast<void>(decoder.signal_end_of_stream());
        core::Expected<hal::DecodedFrame> frame = core::sync_wait(decoder.retrieve(token));
        if (frame && frame.value().frame.valid()) {
          decoded = true;
          break;
        }
      }
      return packet.error();
    }
    if (const Status submitted = decoder.submit_packet(packet.value()); !submitted.ok()) {
      return submitted;
    }
    core::Expected<hal::DecodedFrame> frame = core::sync_wait(decoder.retrieve(token));
    if (frame) {
      decoded = frame.value().frame.valid();
    } else if (frame.error() != core::ErrorCode::not_ready) {
      return frame.error();
    }
  }
  if (!decoded) {
    return core::ErrorCode::decode_failed;
  }

  const std::optional<ffmpeg::YuvLayout> layout = decoder.layout();
  if (!layout || layout->bytes_per_sample != 1) {
    return core::ErrorCode::unsupported_format;
  }
  const std::optional<pipeline::PixelLayout> mapped = pixel_layout(layout->format);
  if (!mapped) {
    return core::ErrorCode::unsupported_format;
  }
  runtime.decoded_width = layout->width;
  runtime.decoded_height = layout->height;
  runtime.pixel_layout = *mapped;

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
  for (const core::Clip& candidate : content_snapshot_.timeline.clips()) {
    if (candidate.offline || candidate.track != track) {
      continue;
    }
    if (clip == nullptr || candidate.timeline_start < clip->timeline_start) {
      clip = &candidate;
    }
  }
  if (clip == nullptr) {
    return nullptr;
  }
  const auto source = content_snapshot_.sources.find(clip->source);
  if (source == content_snapshot_.sources.end()) {
    return nullptr;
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
  decode_config.decoder = decoder_config(state, runtime_.clock.fps_numerator());

  pipeline::ColorConvertConfig color_config;
  color_config.input = pipeline::VideoFrameFormat{state.pixel_layout, state.decoded_width,
                                                  state.decoded_height, kSourceColor};
  // 直接输出 BGRA8 与桌面合成/上屏原生布局一致，消除合成阶段每像素 R/B 交换开销。
  color_config.output = pipeline::VideoFrameFormat{pipeline::PixelLayout::bgra8,
                                                   state.decoded_width, state.decoded_height,
                                                   kWorkingColor};

  pipeline::UploadConfig upload_config;
  upload_config.texture = hal::TextureDescriptor{hal::TextureKind::cpu_buffer,
                                                 hal::PixelFormat::bgra8,
                                                 state.decoded_width, state.decoded_height};
  upload_config.color = kWorkingColor;
  upload_config.input_kind = hal::TextureKind::cpu_buffer;

  const std::string name = "track." + std::to_string(track);
  core::SerialExecutor& decode_executor = runtime_.track_executor(track);
  auto& demux = *state.demux;
  auto& decode = builder.add_stage<pipeline::VideoDecodeStage>(
      name + ".decode", decode_executor,
      std::make_unique<ffmpeg::FFmpegSoftVideoDecoder>(), demux, std::move(decode_config));
  // ColorConvertStage 无共享可变状态（仅线程安全缓冲池），直接挂线程池实现多轨与多帧并行色转。
  auto& color = builder.add_stage<pipeline::ColorConvertStage>(name + ".color", runtime_.pool,
                                                               std::move(color_config));
  auto& upload = builder.add_stage<pipeline::UploadStage>(
      name + ".upload", runtime_.render, surface_.renderer().context(), std::move(upload_config));

  if (builder.connect(decode, color) != core::FlowError::none ||
      builder.connect(color, upload) != core::FlowError::none) {
    return nullptr;
  }
  return &upload;
}

core::VideoStage* VideoFlow::create_compositor(core::VideoFlowBuilder& builder,
                                               const std::vector<core::TrackId>& tracks) {
  pipeline::CompositorConfig config;
  config.renderer.output =
      hal::TextureDescriptor{hal::TextureKind::cpu_buffer, hal::PixelFormat::bgra8,
                             content_snapshot_.canvas_width, content_snapshot_.canvas_height};
  config.renderer.output_color = kWorkingColor;
  return &builder.add_stage<pipeline::CompositorStage>(
      "editor.compositor", runtime_.render, tracks, surface_.renderer(), config,
      core::TrackFallbackConfig{}, &runtime_.params);
}

core::VideoStage* VideoFlow::create_sink(core::VideoFlowBuilder& builder,
                                         core::VideoStage& compositor) {
  (void)compositor;
  return &builder.add_stage<core::PreviewSinkStage>(
      "editor.sink", runtime_.present, surface_, core::PreviewSinkStage::NowFn{},
      &runtime_.present_timer);
}

}  // namespace mediaflow::editor
