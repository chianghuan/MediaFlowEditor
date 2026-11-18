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
#include "mediaflow/core/runtime/flow_builder.hpp"
#include "mediaflow/core/runtime/preview_sink_stage.hpp"
#include "mediaflow/core/runtime/token_admission.hpp"
#include "mediaflow/core/runtime/token_pump.hpp"
#include "mediaflow/core/runtime/transport.hpp"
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

// CompositorStage 消费轨道图层，UploadStage 产出单帧；这里只做预览装配所需的包装。
class PreviewTrackStage final : public mediaflow::core::Stage {
 public:
  PreviewTrackStage(Executor& executor, double scale_x, double scale_y)
      : Stage("preview.track", executor), scale_x_(scale_x), scale_y_(scale_y) {}

 protected:
  Task<StageResult> on_execute(const Token& token) override {
    if (inputs().size() != 1) {
      co_return StageResult::failed(mediaflow::core::StageError::invalid_flow);
    }
    if (token.cancelled()) {
      co_return StageResult::cancelled();
    }
    StageResult upstream = co_await execute_input(0, token);
    if (upstream.status != StageStatus::ok) {
      co_return upstream;
    }
    if (!upstream.frame.valid()) {
      co_return StageResult::missing();
    }

    mediaflow::core::LayerSample sample;
    sample.frame = std::move(upstream.frame);
    sample.track = 1;
    sample.clip = 1;
    // 与 M2 的整数最近邻取样一致：source = floor(destination / scale)。
    sample.transform = mediaflow::core::LayerTransform{scale_x_, scale_y_, 0.5, 0.5};
    std::vector<mediaflow::core::LayerSample> samples;
    samples.push_back(std::move(sample));
    co_return StageResult::success(std::move(samples));
  }

 private:
  double scale_x_;
  double scale_y_;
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

Task<void> run_media_token(Flow& flow, Token token, TokenAdmission::Slot slot,
                           DesktopWindow& window, std::atomic<bool>& stop,
                           std::atomic<bool>& failed, std::atomic<std::size_t>& cancelled,
                           std::atomic<std::size_t>& active, std::condition_variable& stop_signal) {
  const StageResult result = co_await flow.execute(token);
  slot.release();
  if (result.status == StageStatus::cancelled) {
    ++cancelled;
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
  const StreamInfo* video = video_stream(opened.value());
  if (video == nullptr) {
    std::cerr << "素材不包含视频流。\n";
    return 4;
  }
  StreamInfo video_info = *video;

  // source/reader 必须晚于执行器销毁，确保预读协程退出时其引用仍有效。
  ReaderPacketSource source(reader);
  mediaflow::core::ThreadPoolExecutor worker_pool(2, "desktopPreview");
  mediaflow::core::SerialExecutor io_executor(worker_pool);
  mediaflow::core::SerialExecutor decode_executor(worker_pool);
  DemuxStage demux(source, io_executor, decode_executor, DemuxStage::Config{});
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
  auto& color = preview_builder.add_stage<ColorConvertStage>(
      "preview.color", decode_executor,
      ColorConvertConfig{{*input_layout, decoded_layout->width, decoded_layout->height,
                          source_color},
                         converted_format});
  auto& upload = preview_builder.add_stage<UploadStage>(
      "preview.upload", decode_executor, renderer.context(),
      UploadConfig{{mediaflow::hal::TextureKind::cpu_buffer, mediaflow::hal::PixelFormat::rgba8,
                    decoded_layout->width, decoded_layout->height},
                   converted_format.color, mediaflow::hal::TextureKind::cpu_buffer});
  auto& track = preview_builder.add_stage<PreviewTrackStage>(
      decode_executor, static_cast<double>(output_width) / decoded_layout->width,
      static_cast<double>(output_height) / decoded_layout->height);
  CompositorConfig compositor_config;
  compositor_config.renderer.output = {mediaflow::hal::TextureKind::cpu_buffer,
                                       mediaflow::hal::PixelFormat::bgra8, output_width,
                                       output_height};
  compositor_config.renderer.output_color = converted_format.color;
  auto& compositor = preview_builder.add_stage<CompositorStage>(
      "preview.compositor", decode_executor, std::vector<mediaflow::core::TrackId>{1}, renderer,
      compositor_config);
  auto& sink = preview_builder.add_stage<mediaflow::core::PreviewSinkStage>(
      "preview.sink", decode_executor, presenter);
  if (preview_builder.connect(decode, color) != FlowError::none ||
      preview_builder.connect(color, upload) != FlowError::none ||
      preview_builder.connect(upload, track) != FlowError::none ||
      preview_builder.connect(track, compositor) != FlowError::none ||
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

  // 单槽位保证持久 decoder/Demux 不被多个协程重入；忙碌时由 TokenPump 丢帧。
  TokenAdmission admission(1);
  mediaflow::core::FixedIntervalClock clock(options.fps);
  mediaflow::core::InlineExecutor control_base;
  mediaflow::core::SerialExecutor control_executor(control_base);
  mediaflow::core::Transport transport(control_executor);
  mediaflow::core::TransportSnapshot stopped_snapshot;
  std::chrono::nanoseconds last_token_timestamp{0};
  std::atomic<std::size_t> cancelled_tokens = 0;
  std::atomic<std::size_t> active_tokens = 0;
  std::atomic<bool> stop = false;
  std::atomic<bool> flow_failed = false;
  std::mutex stop_mutex;
  std::condition_variable stop_signal;

  std::thread driver([&] {
    mediaflow::core::TokenPump pump(
        admission, clock,
        [&](Token token, TokenAdmission::Slot slot) {
          last_token_timestamp = token.timeline_ts;
          ++active_tokens;
          mediaflow::core::dispatch_on(
              decode_executor,
              run_media_token(flow, std::move(token), std::move(slot), window, stop,
                              flow_failed, cancelled_tokens, active_tokens, stop_signal));
        });
    const mediaflow::core::TransportSnapshot playing =
        mediaflow::core::sync_wait(transport.play());
    mediaflow::core::TokenPumpConfig config;
    // 预检后从时间线零点重新开播；epoch 与硬取消统一由 Transport 发布。
    config.epoch = playing.epoch;
    config.speed = playing.speed;
    config.cancel = transport.cancel_view();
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
  if (flow_failed || !slots_drained || !tokens_drained) {
    std::cerr << "预览驱动停止时发生错误或槽位泄漏。\n";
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
            << "ms，取消 token " << cancelled_tokens.load() << "，传输"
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
