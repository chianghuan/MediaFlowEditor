#include "mediaflow/editor/player_graph.hpp"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <optional>
#include <utility>

#include "mediaflow/core/coroutine/sync_wait.hpp"
#include "mediaflow/core/runtime/flow_builder.hpp"
#include "mediaflow/core/runtime/token.hpp"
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
namespace {

using core::Status;
using hal::StreamKind;

// 源色彩：草稿模型不携带码流色彩元数据，预览路径按 BT.709 / SDR / 有限范围处理。
// TODO: 接入容器/码流色彩元数据后从此处替换。
constexpr hal::ColorInfo kSourceColor{hal::ColorPrimaries::bt709, hal::TransferFunction::sdr,
                                      hal::MatrixCoefficients::bt709, hal::ColorRange::limited,
                                      hal::BitDepth::bit8};

// 合成后工作空间：RGBA8、全范围、不做矩阵变换。
constexpr hal::ColorInfo kWorkingColor{hal::ColorPrimaries::bt709, hal::TransferFunction::sdr,
                                       hal::MatrixCoefficients::identity, hal::ColorRange::full,
                                       hal::BitDepth::bit8};

// 把读取器包装为 DemuxStage 需要的包源；读取本身是同步文件 IO，协程不挂起。
class ReaderPacketSource final : public pipeline::IEncodedPacketSource {
 public:
  explicit ReaderPacketSource(ffmpeg::MultiStreamReader& reader) : reader_(reader) {}

  core::Expected<pipeline::SourcePacket> next(StreamKind kind) override {
    core::Expected<ffmpeg::EncodedPacket> packet =
        core::sync_wait(reader_.next_packet(kind));
    if (!packet) {
      return packet.error();
    }
    return pipeline::SourcePacket{std::move(packet).value(), false};
  }

  core::Status seek(std::chrono::nanoseconds timeline_ts) override {
    return reader_.seek(timeline_ts);
  }

  core::Status flush() override { return reader_.flush(); }

 private:
  ffmpeg::MultiStreamReader& reader_;
};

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
      // 8bit 参考路径不支持 10bit 布局，显式失败而非静默近似。
      return std::nullopt;
  }
  return std::nullopt;
}

hal::DecoderConfig decoder_config(const TrackRuntime& state, std::uint32_t fps) {
  hal::DecoderConfig config;
  // 能力描述仅用于声明 codec；软解不区分具体参数。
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

}  // namespace

PlayerGraph::PlayerGraph(EditorRuntime& runtime, VideoSurface& surface)
    : runtime_(runtime),
      surface_(surface),
      compiler_(
          [this](core::FlowBuilder& builder, core::TrackId track) -> core::Stage* {
            return create_chain(builder, track);
          },
          [this](core::FlowBuilder& builder,
                 const std::vector<core::TrackId>& tracks) -> core::Stage* {
            return create_compositor(builder, tracks);
          },
          [this](core::FlowBuilder& builder, core::Stage& compositor) -> core::Stage* {
            return create_sink(builder, compositor);
          }) {}

PlayerGraph::~PlayerGraph() = default;

core::FlowUpdateResult PlayerGraph::compile(const PlayerContent& content) {
  content_ = &content;
  core::FlowUpdateResult result = compiler_.compile(content.timeline);
  sink_ = static_cast<core::PreviewSinkStage*>(compiler_.sink());
  // 工厂只在编译期调用；不把调用方内容的地址留到下次编译。
  content_ = nullptr;
  return result;
}

Status PlayerGraph::prepare_track(TrackRuntime& runtime, const SourceEntry& source) {
  runtime.reader = std::make_unique<ffmpeg::MultiStreamReader>();
  core::Expected<ffmpeg::ContainerInfo> opened = runtime.reader->open(source.path);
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

  runtime.width = video->video.width;
  runtime.height = video->video.height;
  runtime.codec_name = video->video.codec_name;
  runtime.parameter_sets.clear();
  runtime.parameter_sets.reserve(video->video.parameter_sets.size());
  for (const std::span<const std::uint8_t> set : video->video.parameter_sets) {
    runtime.parameter_sets.emplace_back(set.begin(), set.end());
  }

  // 探测首帧布局：解码输出的像素排布只有解码器知道，链装配前必须确定。
  ffmpeg::FFmpegSoftVideoDecoder decoder;
  if (const Status configured = decoder.configure(decoder_config(runtime, runtime_.clock.fps_numerator()));
      !configured.ok()) {
    return configured;
  }

  core::Token token;
  bool decoded = false;
  for (std::size_t attempt = 0; attempt < 4096 && !decoded; ++attempt) {
    core::Expected<ffmpeg::EncodedPacket> packet =
        core::sync_wait(runtime.reader->next_packet(StreamKind::video));
    if (!packet) {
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

  // 探测消费了读取器位置，回到素材起点供真实链使用。
  if (const Status rewound = runtime.reader->seek(std::chrono::nanoseconds::zero());
      !rewound.ok()) {
    return rewound;
  }
  runtime.packets = std::make_unique<ReaderPacketSource>(*runtime.reader);
  runtime.demux = std::make_unique<pipeline::DemuxStage>(
      *runtime.packets, runtime_.io, runtime_.decode, pipeline::DemuxStage::Config{});
  return {};
}

core::Stage* PlayerGraph::create_chain(core::FlowBuilder& builder, core::TrackId track) {
  if (content_ == nullptr) {
    return nullptr;
  }

  // 一轨一条链：读取源取该轨道最早片段引用的素材；片内换源不在本轮范围内。
  // 离线片段没有可用素材，不能作为链源头。
  const core::Clip* clip = nullptr;
  for (const core::Clip& candidate : content_->timeline.clips()) {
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
  const auto source = content_->sources.find(clip->source);
  if (source == content_->sources.end()) {
    return nullptr;
  }

  TrackRuntime& state = tracks_[track];
  if (state.reader == nullptr) {
    if (const Status prepared = prepare_track(state, source->second); !prepared.ok()) {
      // 不保留半初始化状态，修正输入后重试仍会重新准备。
      tracks_.erase(track);
      return nullptr;
    }
  }

  pipeline::VideoDecodeConfig decode_config;
  decode_config.decoder = decoder_config(state, runtime_.clock.fps_numerator());

  pipeline::ColorConvertConfig color_config;
  color_config.input = pipeline::VideoFrameFormat{state.pixel_layout, state.decoded_width,
                                                  state.decoded_height, kSourceColor};
  color_config.output = pipeline::VideoFrameFormat{pipeline::PixelLayout::rgba8,
                                                   state.decoded_width, state.decoded_height,
                                                   kWorkingColor};

  pipeline::UploadConfig upload_config;
  upload_config.texture = hal::TextureDescriptor{hal::TextureKind::cpu_buffer,
                                                 hal::PixelFormat::rgba8,
                                                 state.decoded_width, state.decoded_height};
  upload_config.color = kWorkingColor;
  upload_config.input_kind = hal::TextureKind::cpu_buffer;

  const std::string name = "track." + std::to_string(track);
  auto& demux = *state.demux;
  auto& decode = builder.add_stage<pipeline::VideoDecodeStage>(
      name + ".decode", runtime_.decode,
      std::make_unique<ffmpeg::FFmpegSoftVideoDecoder>(), demux, std::move(decode_config));
  auto& color = builder.add_stage<pipeline::ColorConvertStage>(name + ".color", runtime_.color,
                                                              std::move(color_config));
  auto& upload = builder.add_stage<pipeline::UploadStage>(
      name + ".upload", runtime_.render, surface_.renderer().context(), std::move(upload_config));

  if (builder.connect(decode, color) != core::FlowError::none ||
      builder.connect(color, upload) != core::FlowError::none) {
    return nullptr;
  }
  return &upload;
}

core::Stage* PlayerGraph::create_compositor(core::FlowBuilder& builder,
                                            const std::vector<core::TrackId>& tracks) {
  if (content_ == nullptr) {
    return nullptr;
  }
  pipeline::CompositorConfig config;
  config.renderer.output =
      hal::TextureDescriptor{hal::TextureKind::cpu_buffer, hal::PixelFormat::bgra8,
                             content_->canvas_width, content_->canvas_height};
  config.renderer.output_color = kWorkingColor;
  return &builder.add_stage<pipeline::CompositorStage>(
      "editor.compositor", runtime_.render, tracks, surface_.renderer(), config,
      core::TrackFallbackConfig{}, &runtime_.params);
}

core::Stage* PlayerGraph::create_sink(core::FlowBuilder& builder, core::Stage& compositor) {
  (void)compositor;
  return &builder.add_stage<core::PreviewSinkStage>("editor.sink", runtime_.present, surface_);
}

}  // namespace mediaflow::editor
