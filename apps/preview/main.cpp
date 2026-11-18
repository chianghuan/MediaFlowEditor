#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <filesystem>
#include <iostream>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "mediaflow/core/coroutine/detached.hpp"
#include "mediaflow/core/coroutine/sync_wait.hpp"
#include "mediaflow/core/executor/inline_executor.hpp"
#include "mediaflow/core/executor/serial_executor.hpp"
#include "mediaflow/core/executor/thread_pool_executor.hpp"
#include "mediaflow/core/runtime/clock_source.hpp"
#include "mediaflow/core/runtime/effect_params.hpp"
#include "mediaflow/core/runtime/flow_builder.hpp"
#include "mediaflow/core/runtime/preview_sink_stage.hpp"
#include "mediaflow/core/runtime/token_admission.hpp"
#include "mediaflow/core/runtime/token_pump.hpp"
#include "mediaflow/core/runtime/transport.hpp"
#include "mediaflow/core/timeline/timeline.hpp"
#include "mediaflow/ffmpeg/multi_stream_reader.hpp"
#include "mediaflow/ffmpeg/soft_video_decoder.hpp"
#include "mediaflow/pipeline/color_convert_stage.hpp"
#include "mediaflow/pipeline/compositor_stage.hpp"
#include "mediaflow/pipeline/demux_stage.hpp"
#include "mediaflow/pipeline/upload_stage.hpp"
#include "mediaflow/pipeline/video_decode_stage.hpp"
#include "mediaflow/platform/desktop_preview/desktop_renderer.hpp"
#include "mediaflow/platform/desktop_preview/desktop_window.hpp"
#include "mediaflow/platform/desktop_preview/test_pattern_source.hpp"

namespace {

using mediaflow::core::ErrorCode;
using mediaflow::core::Executor;
using mediaflow::core::Expected;
using mediaflow::core::Flow;
using mediaflow::core::FlowBuilder;
using mediaflow::core::FlowBuildResult;
using mediaflow::core::FlowError;
using mediaflow::core::StageResult;
using mediaflow::core::StageStatus;
using mediaflow::core::Status;
using mediaflow::core::Task;
using mediaflow::core::Token;
using mediaflow::core::TokenAdmission;
using mediaflow::ffmpeg::ContainerInfo;
using mediaflow::ffmpeg::FFmpegSoftVideoDecoder;
using mediaflow::ffmpeg::MultiStreamReader;
using mediaflow::ffmpeg::StreamInfo;
using mediaflow::ffmpeg::StreamKind;
using mediaflow::ffmpeg::YuvFormat;
using mediaflow::ffmpeg::YuvLayout;
using mediaflow::pipeline::ColorConvertConfig;
using mediaflow::pipeline::ColorConvertStage;
using mediaflow::pipeline::CompositorConfig;
using mediaflow::pipeline::CompositorStage;
using mediaflow::pipeline::DemuxStage;
using mediaflow::pipeline::IEncodedPacketSource;
using mediaflow::pipeline::PixelLayout;
using mediaflow::pipeline::SourcePacket;
using mediaflow::pipeline::UploadConfig;
using mediaflow::pipeline::UploadStage;
using mediaflow::pipeline::VideoDecodeConfig;
using mediaflow::pipeline::VideoDecodeStage;
using mediaflow::pipeline::VideoFrameFormat;
using mediaflow::platform::desktop_preview::DesktopCpuRenderer;
using mediaflow::platform::desktop_preview::DesktopPresenter;
using mediaflow::platform::desktop_preview::DesktopWindow;
using mediaflow::platform::desktop_preview::DesktopWindowConfig;
using mediaflow::platform::desktop_preview::TestPatternSource;

struct Options {
  std::uint32_t fps = 30;
  std::uint32_t width = 0;
  std::uint32_t height = 0;
  bool test_pattern = false;
  std::wstring media_path;
};

class ReaderPacketSource final : public IEncodedPacketSource {
 public:
  explicit ReaderPacketSource(MultiStreamReader& reader) : reader_(reader) {}

  Expected<SourcePacket> next(mediaflow::hal::StreamKind kind) override {
    // MultiStreamReader 的协程只包装同步文件读取；所有调用均固定在 Demux 的 IO strand。
    Expected<mediaflow::ffmpeg::EncodedPacket> packet =
        mediaflow::core::sync_wait(reader_.next_packet(kind));
    if (!packet) {
      return packet.error();
    }
    return SourcePacket{std::move(packet).value(), false};
  }

  Status seek(std::chrono::nanoseconds timeline_ts) override {
    return reader_.seek(timeline_ts);
  }

  Status flush() override { return reader_.flush(); }

 private:
  MultiStreamReader& reader_;
};

struct PreflightState {
  std::mutex mutex;
  std::condition_variable signal;
  bool done = false;
  StageResult result;
};

Task<void> run_preflight(Flow& flow, Token token, PreflightState& state) {
  StageResult result = co_await flow.execute(token);
  {
    std::lock_guard<std::mutex> lock(state.mutex);
    state.result = std::move(result);
    state.done = true;
  }
  state.signal.notify_all();
}

// [dbg] 临时统计：每帧链路的最终状态，用于解释「发放 - 呈现」的差额。
struct TokenStats {
  std::atomic<std::size_t> ok{0};
  std::atomic<std::size_t> missing{0};
  std::atomic<std::size_t> no_material{0};
  std::atomic<std::size_t> end_of_stream{0};
  std::atomic<std::size_t> end_of_file{0};
  std::atomic<std::size_t> skipped{0};
  std::atomic<std::size_t> cancelled{0};
  std::atomic<std::size_t> failed{0};
};

Task<void> run_media_token(Flow& flow, Token token, TokenAdmission::Slot slot,
                           DesktopWindow& window, std::atomic<bool>& stop,
                           std::atomic<bool>& failed, std::atomic<bool>& reached_eof,
                           TokenStats& stats, std::atomic<std::size_t>& active,
                           std::condition_variable& stop_signal) {
  const StageResult result = co_await flow.execute(token);
  slot.release();
  switch (result.status) {
    case StageStatus::ok:
      ++stats.ok;
      break;
    case StageStatus::missing:
      if (stats.missing.fetch_add(1) < 12) {
        std::cerr << "[dbg] missing token " << token.id << " ts="
                  << std::chrono::duration_cast<std::chrono::milliseconds>(token.timeline_ts).count()
                  << "ms\n";
      }
      break;
    case StageStatus::no_material:
      // 编辑语义上本拍无素材（时间线空隙或片段已结束）：不出帧，预览保留上一帧。
      ++stats.no_material;
      break;
    case StageStatus::end_of_stream:
      // 单轨到流尾：token 照常推进，合成层填透明，不停止发放。
      ++stats.end_of_stream;
      break;
    case StageStatus::end_of_file:
      // 整条流到流尾：反馈给播放控制，停止发放 token。
      ++stats.end_of_file;
      reached_eof = true;
      stop = true;
      break;
    case StageStatus::skipped:
      ++stats.skipped;
      break;
    case StageStatus::cancelled:
      ++stats.cancelled;
      break;
    default:
      ++stats.failed;
      break;
  }
  --active;
  stop_signal.notify_all();
  if (result.status == StageStatus::failed && window.is_open()) {
    failed = true;
    stop = true;
    stop_signal.notify_all();
    window.close();
  }
}

std::optional<std::pair<std::uint32_t, std::uint32_t>> parse_size(std::wstring_view value) {
  const std::size_t separator = value.find(L'x');
  if (separator == std::wstring_view::npos || separator == 0 || separator + 1 == value.size()) {
    return std::nullopt;
  }
  try {
    const auto width = std::stoul(std::wstring(value.substr(0, separator)));
    const auto height = std::stoul(std::wstring(value.substr(separator + 1)));
    if (width == 0 || height == 0 || width > 8192 || height > 8192) {
      return std::nullopt;
    }
    return std::pair<std::uint32_t, std::uint32_t>{width, height};
  } catch (...) {
    return std::nullopt;
  }
}

std::optional<Options> parse_options(int argc, wchar_t** argv) {
  Options options;
  for (int index = 1; index < argc; ++index) {
    const std::wstring_view argument = argv[index];
    if (argument == L"--test-pattern") {
      if (options.test_pattern || !options.media_path.empty()) {
        return std::nullopt;
      }
      options.test_pattern = true;
      continue;
    }
    if (argument == L"--fps" && index + 1 < argc) {
      try {
        const unsigned long fps = std::stoul(argv[++index]);
        if (fps == 0 || fps > 240) {
          return std::nullopt;
        }
        options.fps = fps;
      } catch (...) {
        return std::nullopt;
      }
      continue;
    }
    if (argument == L"--size" && index + 1 < argc) {
      const auto size = parse_size(argv[++index]);
      if (!size) {
        return std::nullopt;
      }
      options.width = size->first;
      options.height = size->second;
      continue;
    }
    if (!argument.empty() && argument.front() != L'-' && !options.test_pattern &&
        options.media_path.empty()) {
      options.media_path = argv[index];
      continue;
    }
    return std::nullopt;
  }
  if (options.test_pattern == options.media_path.empty()) {
    return options;
  }
  return std::nullopt;
}

std::string utf8_path(const std::wstring& path) {
  const std::u8string encoded = std::filesystem::path(path).u8string();
  return std::string(encoded.begin(), encoded.end());
}

const StreamInfo* video_stream(const ContainerInfo& container) {
  if (!container.video_stream_index.has_value()) {
    return nullptr;
  }
  for (const StreamInfo& stream : container.streams) {
    if (stream.kind == StreamKind::video &&
        stream.stream_index == container.video_stream_index.value()) {
      return &stream;
    }
  }
  return nullptr;
}

std::optional<PixelLayout> pixel_layout(YuvFormat format) {
  switch (format) {
    case YuvFormat::yuv420p:
      return PixelLayout::yuv420p;
    case YuvFormat::yuv422p:
      return PixelLayout::yuv422p;
    case YuvFormat::yuv444p:
      return PixelLayout::yuv444p;
    default:
      return std::nullopt;
  }
}

int run_test_pattern(const Options& options) {
  const std::uint32_t width = options.width == 0 ? 640 : options.width;
  const std::uint32_t height = options.height == 0 ? 360 : options.height;
  DesktopWindow window(
      DesktopWindowConfig{width, height, L"MediaFlow 桌面预览 - 测试图卡"});
  const Status created = window.create();
  if (!created.ok()) {
    std::cerr << "无法创建预览窗口。\n";
    return 1;
  }

  DesktopPresenter presenter(window);
  DesktopCpuRenderer renderer;
  mediaflow::core::InlineExecutor executor;
  FlowBuilder builder;
  auto& source = builder.add_stage<TestPatternSource>("preview.test_pattern", executor,
                                                       renderer.context(), width, height);
  auto& sink = builder.add_stage<mediaflow::core::PreviewSinkStage>("preview.sink", executor,
                                                                    presenter);
  if (builder.connect(source, sink) != FlowError::none ||
      builder.set_output(sink) != FlowError::none) {
    std::cerr << "无法装配预览流。\n";
    window.close();
    return 1;
  }
  FlowBuildResult built = builder.build();
  if (!built.ok()) {
    std::cerr << "预览流校验失败。\n";
    window.close();
    return 1;
  }
  Flow flow = std::move(built.flow);

  TokenAdmission admission(2);
  mediaflow::core::FixedIntervalClock clock(options.fps);
  mediaflow::core::SerialExecutor control_executor(executor);
  mediaflow::core::Transport transport(control_executor);
  std::atomic<bool> stop = false;
  std::atomic<bool> flow_failed = false;
  std::mutex stop_mutex;
  std::condition_variable stop_signal;

  std::thread driver([&] {
    mediaflow::core::TokenPump pump(
        admission, clock,
        [&](Token token, TokenAdmission::Slot slot) {
          const StageResult result = mediaflow::core::sync_wait(flow.execute(token));
          slot.release();
          if (result.status == StageStatus::failed && window.is_open()) {
            flow_failed = true;
            stop = true;
            stop_signal.notify_all();
            window.close();
          }
        });
    const mediaflow::core::TransportSnapshot playing =
        mediaflow::core::sync_wait(transport.play());
    mediaflow::core::TokenPumpConfig config;
    config.epoch = playing.epoch;
    config.speed = playing.speed;
    config.cancel = transport.cancel_view();
    // 预览不做丢帧/追帧（那是音视频同步的职责）；负预算即永不迟到。
    config.deadline_budget = std::chrono::nanoseconds(-1);
    pump.start(config);
    if (pump.next_index() > 0) {
      mediaflow::core::sync_wait(transport.advance(
          clock.frame_interval() * static_cast<std::int64_t>(pump.next_index())));
    }
    auto next = std::chrono::steady_clock::now();
    while (!stop.load()) {
      next += clock.frame_interval();
      std::unique_lock<std::mutex> lock(stop_mutex);
      if (stop_signal.wait_until(lock, next, [&] { return stop.load(); })) {
        break;
      }
      lock.unlock();
      pump.pump();
      mediaflow::core::sync_wait(transport.advance(clock.frame_interval()));
    }
    pump.stop();
    mediaflow::core::sync_wait(transport.stop(admission));
    admission.close();
  });

  const int window_result = window.run_message_loop();
  stop = true;
  stop_signal.notify_all();
  driver.join();
  const bool drained = admission.wait_for_drain(std::chrono::seconds(1));
  // 池内纹理持有上游 FrameRef，必须早于 Flow 析构释放。
  renderer.release_resources();
  if (flow_failed || !drained) {
    std::cerr << "预览驱动停止时发生错误或槽位泄漏。\n";
    return 1;
  }
  return window_result == -1 ? 1 : window_result;
}

int run_media(const Options& options) {
  MultiStreamReader reader;
  Expected<ContainerInfo> opened = reader.open(utf8_path(options.media_path));
  if (!opened) {
    std::cerr << "无法打开素材文件，请检查路径和容器格式。\n";
    return 3;
  }
  // 画中画：同一素材再开一路独立的 reader，模拟多路（多解码器）输入。
  MultiStreamReader pip_reader;
  if (!pip_reader.open(utf8_path(options.media_path))) {
    std::cerr << "无法为画中画打开素材文件。\n";
    return 3;
  }
  const StreamInfo* video = video_stream(opened.value());
  if (video == nullptr) {
    std::cerr << "素材不包含视频流。\n";
    return 4;
  }
  StreamInfo video_info = *video;
  // 编辑时间线上的素材时长（源时刻区间）。容器未给出时长时退化为一小时，
  // 实际停机由解码 EOS 先发生。
  const std::chrono::nanoseconds media_span =
      opened.value().duration > std::chrono::nanoseconds::zero()
          ? opened.value().duration
          : std::chrono::hours(1);

  // source/reader 必须晚于执行器销毁，确保预读协程退出时其引用仍有效。
  // 线程池按 strand 分工：主路 IO/解码/色彩转换、画中画 IO/解码/色彩转换、
  // 渲染合成、呈现各占一条，互不抢占；两路的重活可以真正并行。
  ReaderPacketSource source(reader);
  ReaderPacketSource pip_source(pip_reader);
  mediaflow::core::ThreadPoolExecutor worker_pool(8, "desktopPreview");
  mediaflow::core::SerialExecutor io_executor(worker_pool);
  mediaflow::core::SerialExecutor decode_executor(worker_pool);
  mediaflow::core::SerialExecutor color_executor(worker_pool);
  mediaflow::core::SerialExecutor pip_io_executor(worker_pool);
  mediaflow::core::SerialExecutor pip_decode_executor(worker_pool);
  mediaflow::core::SerialExecutor pip_color_executor(worker_pool);
  mediaflow::core::SerialExecutor render_executor(worker_pool);
  mediaflow::core::SerialExecutor present_executor(worker_pool);
  DemuxStage demux(source, io_executor, decode_executor, DemuxStage::Config{});
  DemuxStage pip_demux(pip_source, pip_io_executor, pip_decode_executor, DemuxStage::Config{});
  DesktopCpuRenderer renderer;

  mediaflow::hal::ColorInfo source_color;
  source_color.primaries = mediaflow::hal::ColorPrimaries::bt709;
  source_color.transfer = mediaflow::hal::TransferFunction::sdr;
  source_color.matrix = mediaflow::hal::MatrixCoefficients::bt709;
  source_color.range = mediaflow::hal::ColorRange::limited;
  source_color.bit_depth = mediaflow::hal::BitDepth::bit8;

  auto decoder = std::make_unique<FFmpegSoftVideoDecoder>();
  FFmpegSoftVideoDecoder* const decoder_instance = decoder.get();
  VideoDecodeConfig decode_config;
  decode_config.decoder.selected_capabilities = decoder->query_capabilities();
  decode_config.decoder.selected_capabilities.codec = video_info.video.codec_name;
  decode_config.decoder.width = video_info.video.width;
  decode_config.decoder.height = video_info.video.height;
  decode_config.decoder.fps_numerator = options.fps;
  decode_config.decoder.fps_denominator = 1;
  decode_config.decoder.parameter_sets = video_info.video.parameter_sets;
  decode_config.decoder.output_color = source_color;

  // 画中画解码器：与主路同素材、同尺寸，但持有独立的解码器实例与取包游标。
  auto pip_decoder = std::make_unique<FFmpegSoftVideoDecoder>();
  VideoDecodeConfig pip_decode_config = decode_config;
  pip_decode_config.decoder.selected_capabilities = pip_decoder->query_capabilities();
  pip_decode_config.decoder.selected_capabilities.codec = video_info.video.codec_name;

  FlowBuilder builder;
  auto& decode = builder.add_stage<VideoDecodeStage>(
      "preview.decode", decode_executor, std::move(decoder), demux, decode_config);
  if (builder.set_output(decode) != FlowError::none) {
    std::cerr << "无法装配视频解码阶段。\n";
    return 1;
  }
  FlowBuildResult decode_built = builder.build();
  if (!decode_built.ok()) {
    std::cerr << "视频解码流校验失败。\n";
    return 1;
  }
  Flow flow = std::move(decode_built.flow);

  // 首帧在创建窗口前产出；同一 Stage、同一 decoder 随后直接扩展到完整预览图。
  Token first_token;
  first_token.epoch = 1;
  first_token.timeline_ts = std::chrono::seconds(1);
  PreflightState preflight;
  mediaflow::core::dispatch_on(decode_executor,
                               run_preflight(flow, first_token, preflight));
  {
    std::unique_lock<std::mutex> lock(preflight.mutex);
    preflight.signal.wait(lock, [&] { return preflight.done; });
  }
  if (preflight.result.status != StageStatus::ok || !preflight.result.frame.valid()) {
    std::cerr << "首帧解码失败，素材可能已损坏或使用了不支持的编码。\n";
    return 5;
  }
  preflight.result.frame.reset();

  const std::optional<YuvLayout> decoded_layout = decoder_instance->layout();
  if (!decoded_layout.has_value()) {
    std::cerr << "首帧解码失败，无法确定像素布局。\n";
    return 5;
  }
  const std::optional<PixelLayout> input_layout = pixel_layout(decoded_layout->format);
  if (!input_layout.has_value() || decoded_layout->bytes_per_sample != 1) {
    std::cerr << "首帧像素格式不受桌面预览支持。\n";
    return 6;
  }

  const std::uint32_t output_width =
      options.width == 0 ? decoded_layout->width : options.width;
  const std::uint32_t output_height =
      options.height == 0 ? decoded_layout->height : options.height;
  DesktopWindow window(DesktopWindowConfig{
      output_width, output_height,
      L"MediaFlow 桌面预览 - " + std::filesystem::path(options.media_path).filename().wstring()});
  DesktopPresenter presenter(window);

  VideoFrameFormat converted_format{PixelLayout::rgba8, decoded_layout->width,
                                    decoded_layout->height, source_color};
  converted_format.color.matrix = mediaflow::hal::MatrixCoefficients::identity;
  converted_format.color.range = mediaflow::hal::ColorRange::full;

  FlowBuilder preview_builder(std::move(flow));
  const ColorConvertConfig color_config{{*input_layout, decoded_layout->width,
                                         decoded_layout->height, source_color},
                                        converted_format};
  const UploadConfig upload_config{
      {mediaflow::hal::TextureKind::cpu_buffer, mediaflow::hal::PixelFormat::rgba8,
       decoded_layout->width, decoded_layout->height},
      converted_format.color,
      mediaflow::hal::TextureKind::cpu_buffer};
  // 轨道链止于上传；构图参数由控制面发布，合成阶段按 (track, clip) 取用。
  // 轨道 1 铺满画布，轨道 2 占右上角 1/4，translate 以输出像素为单位。
  mediaflow::core::EffectParamsVersion effect_params;
  auto params = std::make_shared<mediaflow::core::EffectParams>();
  params->set(1, 1,
              mediaflow::core::LayerTransform{
                  static_cast<double>(output_width) / decoded_layout->width,
                  static_cast<double>(output_height) / decoded_layout->height, 0.5, 0.5});
  params->set(2, 2,
              mediaflow::core::LayerTransform{
                  0.5, 0.5, static_cast<double>(output_width) * 0.5 + 0.5, 0.5});
  effect_params.publish(std::move(params));

  auto& color =
      preview_builder.add_stage<ColorConvertStage>("preview.color", color_executor, color_config);
  auto& upload = preview_builder.add_stage<UploadStage>("preview.upload", render_executor,
                                                        renderer.context(), upload_config);

  // 画中画：独立解码 → 色彩转换 → 导入，最后作为轨 2 的图层交给同一合成器。
  auto& pip_decode = preview_builder.add_stage<VideoDecodeStage>(
      "preview.decode.pip", pip_decode_executor, std::move(pip_decoder), pip_demux,
      pip_decode_config);
  auto& pip_color =
      preview_builder.add_stage<ColorConvertStage>("preview.color.pip", pip_color_executor,
                                                   color_config);
  auto& pip_upload = preview_builder.add_stage<UploadStage>(
      "preview.upload.pip", render_executor, renderer.context(), upload_config);

  CompositorConfig compositor_config;
  compositor_config.renderer.output = {mediaflow::hal::TextureKind::cpu_buffer,
                                       mediaflow::hal::PixelFormat::bgra8, output_width,
                                       output_height};
  compositor_config.renderer.output_color = converted_format.color;
  auto& compositor = preview_builder.add_stage<CompositorStage>(
      "preview.compositor", render_executor, std::vector<mediaflow::core::TrackId>{1, 2}, renderer,
      compositor_config, mediaflow::core::TrackFallbackConfig{}, &effect_params);
  auto& sink = preview_builder.add_stage<mediaflow::core::PreviewSinkStage>(
      "preview.sink", present_executor, presenter);
  if (preview_builder.connect(decode, color) != FlowError::none ||
      preview_builder.connect(color, upload) != FlowError::none ||
      preview_builder.connect(pip_decode, pip_color) != FlowError::none ||
      preview_builder.connect(pip_color, pip_upload) != FlowError::none ||
      preview_builder.connect(upload, compositor) != FlowError::none ||
      preview_builder.connect(pip_upload, compositor) != FlowError::none ||
      preview_builder.connect(compositor, sink) != FlowError::none ||
      preview_builder.set_output(sink) != FlowError::none) {
    std::cerr << "无法装配真实素材预览流。\n";
    return 1;
  }
  FlowBuildResult preview_built = preview_builder.build();
  if (!preview_built.ok()) {
    std::cerr << "真实素材预览流校验失败。\n";
    return 1;
  }
  flow = std::move(preview_built.flow);

  const Status created = window.create();
  if (!created.ok()) {
    std::cerr << "无法创建预览窗口。\n";
    return 1;
  }

  // 槽位数 = 承载 token 的 strand 数（解码、色彩转换、渲染合成、呈现）。
  // 实测：提到 6 只会增加在途延迟，吞吐不变（90fps 时钟下 57.2 → 57.5fps）。
  TokenAdmission admission(4);

  // 编辑时间线：主画面与画中画各一个片段，都是整段素材。控制面按时间线把
  // 每个 token 解析成逐轨源时刻；停机也以时间线尾（而非单轨 EOS）为准。
  mediaflow::core::Timeline timeline;
  // 主轨：正放，从 0 开始，走完整段素材。
  mediaflow::core::Clip main_clip;
  main_clip.id = 1;
  main_clip.track = 1;
  main_clip.source = 1;
  main_clip.layer = 0;
  main_clip.source_out = media_span;
  if (!timeline.add_clip(main_clip).ok()) {
    std::cerr << "时间线片段无效。\n";
    return 1;
  }
  // 画中画：倒放，从素材末尾 3s 倒着播到 0。
  mediaflow::core::Clip pip_clip;
  pip_clip.id = 2;
  pip_clip.track = 2;
  pip_clip.source = 1;
  pip_clip.layer = 1;
  pip_clip.source_in = media_span;
  pip_clip.source_out = std::chrono::nanoseconds::zero();
  pip_clip.reversed = true;
  if (!timeline.add_clip(pip_clip).ok()) {
    std::cerr << "时间线片段无效。\n";
    return 1;
  }
  const std::chrono::nanoseconds timeline_end = timeline.duration();

  mediaflow::core::FixedIntervalClock clock(options.fps);
  mediaflow::core::InlineExecutor control_base;
  mediaflow::core::SerialExecutor control_executor(control_base);
  mediaflow::core::Transport transport(control_executor);
  mediaflow::core::TransportSnapshot stopped_snapshot;
  std::chrono::nanoseconds last_token_timestamp{0};
  std::size_t issued_tokens = 0;
  std::size_t dropped_tokens = 0;
  TokenStats token_stats;
  std::atomic<std::size_t> active_tokens = 0;
  std::atomic<bool> stop = false;
  std::atomic<bool> flow_failed = false;
  std::atomic<bool> reached_eof = false;
  std::mutex stop_mutex;
  std::condition_variable stop_signal;

  std::thread driver([&] {
    mediaflow::core::TokenPump pump(
        admission, clock,
        [&](Token token, TokenAdmission::Slot slot) {
          // 时间线尾属于播控：到点即停泵，不再执行这条 token。
          if (token.timeline_ts >= timeline_end) {
            stop = true;
            stop_signal.notify_all();
            slot.release();
            return;
          }
          last_token_timestamp = token.timeline_ts;
          ++active_tokens;
          mediaflow::core::dispatch_on(
              decode_executor,
              run_media_token(flow, std::move(token), std::move(slot), window, stop,
                              flow_failed, reached_eof, token_stats, active_tokens, stop_signal));
        });
    const mediaflow::core::TransportSnapshot playing =
        mediaflow::core::sync_wait(transport.play());
    mediaflow::core::TokenPumpConfig config;
    // 预检后从时间线零点重新开播；epoch 与硬取消统一由 Transport 发布。
    config.epoch = playing.epoch;
    config.speed = playing.speed;
    config.cancel = transport.cancel_view();
    // 控制面按时间线解析逐轨素材：token 携带源时刻，active_tracks 收窄到有片段的轨道。
    config.clip_resolver = [&timeline](std::chrono::nanoseconds timeline_ts) {
      return mediaflow::core::resolve_clip_requests(timeline, timeline_ts);
    };
    // 预览不做丢帧/追帧（那是音视频同步的职责）；负预算即永不迟到。
    config.deadline_budget = std::chrono::nanoseconds(-1);
    pump.start(config);
    if (pump.next_index() > 0) {
      mediaflow::core::sync_wait(transport.advance(
          clock.frame_interval() * static_cast<std::int64_t>(pump.next_index())));
    }
    auto next = std::chrono::steady_clock::now();
    // 播放头越过时间线时长即结束（时间线 EOF），不依赖单轨 EOS 聚合。
    while (!stop.load() && clock.timestamp(pump.next_index()) < timeline_end) {
      next += clock.frame_interval();
      std::unique_lock<std::mutex> lock(stop_mutex);
      if (stop_signal.wait_until(lock, next, [&] { return stop.load(); })) {
        break;
      }
      lock.unlock();
      pump.pump();
      mediaflow::core::sync_wait(transport.advance(clock.frame_interval()));
    }
    pump.stop();
    // 停泵后让在途 token 完成呈现：transport.stop 会递增代次，提前调用会取消尾帧。
    // 停机可能由时间线尾或单轨 EOS/失败触发，都先排空在途 token（有界等待）。
    {
      std::unique_lock<std::mutex> lock(stop_mutex);
      stop_signal.wait_for(lock, std::chrono::seconds(2),
                           [&] { return active_tokens.load() == 0; });
    }
    issued_tokens = pump.issued();
    dropped_tokens = pump.dropped();
    stopped_snapshot = mediaflow::core::sync_wait(transport.stop(admission));
    admission.close();
  });

  const int window_result = window.run_message_loop();
  stop = true;
  stop_signal.notify_all();
  driver.join();
  const bool slots_drained = admission.wait_for_drain(std::chrono::seconds(1));
  std::unique_lock<std::mutex> stop_lock(stop_mutex);
  const bool tokens_drained = stop_signal.wait_for(
      stop_lock, std::chrono::seconds(1), [&] { return active_tokens.load() == 0; });
  stop_lock.unlock();
  // 池内纹理持有上游 FrameRef（指向 Flow 内阶段池），必须早于 Flow 析构释放。
  renderer.release_resources();
  if (flow_failed || !slots_drained || !tokens_drained) {
    std::cerr << "预览驱动停止时发生错误（流失败=" << flow_failed
              << "，槽位未排空=" << !slots_drained << "，在途 token=" << active_tokens.load()
              << "）。\n";
    return 1;
  }

  const DesktopPresenter::Snapshot snapshot = presenter.snapshot();
  std::cout << "预览统计：呈现 " << sink.presented() << " 帧，帧缓冲 " << snapshot.width
            << "x" << snapshot.height << "，解码器复用实例 "
            << (decoder_instance == &decode.decoder() ? 1 : 0) << "，末 token "
            << std::chrono::duration_cast<std::chrono::milliseconds>(last_token_timestamp).count()
            << "ms，播放头 "
            << std::chrono::duration_cast<std::chrono::milliseconds>(stopped_snapshot.playhead)
                   .count()
            << "ms，完成 ok/missing/none/eos/eof/skipped/cancelled/failed = "
            << token_stats.ok.load() << "/" << token_stats.missing.load() << "/"
            << token_stats.no_material.load() << "/" << token_stats.end_of_stream.load() << "/"
            << token_stats.end_of_file.load() << "/" << token_stats.skipped.load() << "/"
            << token_stats.cancelled.load() << "/" << token_stats.failed.load()
            << "，发放 token " << issued_tokens << "，无槽位丢弃 "
            << dropped_tokens << "，传输"
            << (stopped_snapshot.state == mediaflow::core::TransportState::stopped ? "已停止"
                                                                                   : "未停止")
            << "。\n";
  return window_result == -1 ? 1 : window_result;
}

}  // namespace

int wmain(int argc, wchar_t** argv) {
  const std::optional<Options> options = parse_options(argc, argv);
  if (!options) {
    std::cerr << "用法：mediaflow_windows_preview <素材路径> [--fps <n>] [--size <宽x高>]\n"
                 "      mediaflow_windows_preview --test-pattern [--fps <n>] [--size <宽x高>]\n";
    return 2;
  }
  return options->test_pattern ? run_test_pattern(*options) : run_media(*options);
}
