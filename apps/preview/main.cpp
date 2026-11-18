// 桌面预览：草稿 → 编辑器 → 窗口。
//
// 媒体模式只负责把「素材路径」翻译成一份内建草稿（画布取素材尺寸），之后
// 尺寸、轨道装配、播放推进全部交给编辑器；测试图卡模式保留一条最小直连流。

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cwctype>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <iterator>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include "mediaflow/core/coroutine/sync_wait.hpp"
#include "mediaflow/core/error.hpp"
#include "mediaflow/core/executor/inline_executor.hpp"
#include "mediaflow/core/runtime/clock_source.hpp"
#include "mediaflow/core/runtime/flow_builder.hpp"
#include "mediaflow/core/runtime/preview_sink_stage.hpp"
#include "mediaflow/core/runtime/token_admission.hpp"
#include "mediaflow/core/runtime/token_pump.hpp"
#include "mediaflow/core/runtime/transport.hpp"
#include "mediaflow/draft/draft_asset.hpp"
#include "mediaflow/editor/editor.hpp"
#include "mediaflow/editor/media_probe.hpp"
#include "mediaflow/editor/player.hpp"
#include "mediaflow/platform/desktop_preview/desktop_renderer.hpp"
#include "mediaflow/platform/desktop_preview/desktop_surface.hpp"
#include "mediaflow/platform/desktop_preview/desktop_window.hpp"
#include "mediaflow/platform/desktop_preview/test_pattern_source.hpp"

namespace {

using mediaflow::core::ErrorCode;
using mediaflow::core::Expected;
using mediaflow::core::SourceId;
using mediaflow::core::Status;
using mediaflow::draft::AssetOpener;
using mediaflow::editor::EditorConfig;
using mediaflow::editor::MediaFlowEditor;
using mediaflow::editor::MediaFlowPlayer;
using mediaflow::editor::MediaProbe;
using mediaflow::platform::desktop_preview::DesktopSurfaceConfig;
using mediaflow::platform::desktop_preview::DesktopVideoSurface;

struct Options {
  std::uint32_t fps = 30;
  std::uint32_t width = 0;
  std::uint32_t height = 0;
  std::uint64_t max_frames = 0;
  bool test_pattern = false;
  std::wstring input;
};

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
      if (options.test_pattern || !options.input.empty()) {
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
    if (argument == L"--frames" && index + 1 < argc) {
      try {
        const unsigned long long frames = std::stoull(argv[++index]);
        options.max_frames = frames;
      } catch (...) {
        return std::nullopt;
      }
      continue;
    }
    if (!argument.empty() && argument.front() != L'-' && options.input.empty()) {
      options.input = argv[index];
      continue;
    }
    return std::nullopt;
  }
  if (options.test_pattern == options.input.empty()) {
    return options;
  }
  return std::nullopt;
}

std::string utf8_path(const std::wstring& path) {
  const std::u8string encoded = std::filesystem::path(path).u8string();
  return std::string(encoded.begin(), encoded.end());
}

std::string utf8_path(const std::filesystem::path& path) {
  const std::u8string encoded = path.u8string();
  return std::string(encoded.begin(), encoded.end());
}

// 桌面宿主：只校验文件可打开；容器探测与解码由编辑器内部完成。
class DesktopAssetOpener final : public AssetOpener {
 public:
  Expected<SourceId> open(std::string_view, std::string_view path) override {
    const std::string text(path);
    const std::u8string encoded(text.begin(), text.end());
    std::error_code error;
    if (!std::filesystem::is_regular_file(std::filesystem::path(encoded), error) || error) {
      return ErrorCode::container_open_failed;
    }
    return SourceId{++next_};
  }

 private:
  SourceId next_ = 0;
};

std::string media_draft(const std::string& file, std::uint32_t width, std::uint32_t height,
                        std::chrono::nanoseconds duration) {
  const auto end_ms =
      std::max<std::int64_t>(1, std::chrono::duration_cast<std::chrono::milliseconds>(duration).count());
  return std::string(R"json({"canvas":{"width":)json") + std::to_string(width) +
         R"json(,"height":)json" + std::to_string(height) +
         R"json(},"assets":[{"id":"a","path":")json" + file +
         R"json("}],"tracks":[{"id":"t1","kind":"video","clips":[{"type":"video",)json"
         R"json("asset":"a","timeline":{"start":0,"end":)json" +
         std::to_string(end_ms) + R"json(},"source":{"in":0,"out":)json" +
         std::to_string(end_ms) + R"json(}}]}]})json";
}

bool has_json_suffix(const std::wstring& path) {
  std::wstring lower = path;
  for (wchar_t& character : lower) {
    character = static_cast<wchar_t>(std::towlower(character));
  }
  return lower.size() >= 5 && lower.compare(lower.size() - 5, 5, L".json") == 0;
}

std::string read_text_file(const std::wstring& path) {
  std::ifstream stream(std::filesystem::path(path), std::ios::binary);
  if (!stream) {
    return {};
  }
  return std::string(std::istreambuf_iterator<char>(stream), std::istreambuf_iterator<char>());
}

int run_test_pattern(const Options& options) {
  const std::uint32_t width = options.width == 0 ? 640 : options.width;
  const std::uint32_t height = options.height == 0 ? 360 : options.height;
  mediaflow::platform::desktop_preview::DesktopWindow window(
      mediaflow::platform::desktop_preview::DesktopWindowConfig{
          width, height, L"MediaFlow 桌面预览 - 测试图卡"});
  const Status created = window.create();
  if (!created.ok()) {
    std::cerr << "无法创建预览窗口。\n";
    return 1;
  }

  mediaflow::platform::desktop_preview::DesktopPresenter presenter(window);
  mediaflow::platform::desktop_preview::DesktopCpuRenderer renderer;
  mediaflow::core::InlineExecutor executor;
  mediaflow::core::FlowBuilder builder;
  auto& source = builder.add_stage<mediaflow::platform::desktop_preview::TestPatternSource>(
      "preview.test_pattern", executor, renderer.context(), width, height);
  auto& sink = builder.add_stage<mediaflow::core::PreviewSinkStage>("preview.sink", executor,
                                                                    presenter);
  if (builder.connect(source, sink) != mediaflow::core::FlowError::none ||
      builder.set_output(sink) != mediaflow::core::FlowError::none) {
    std::cerr << "无法装配预览流。\n";
    window.close();
    return 1;
  }
  mediaflow::core::FlowBuildResult built = builder.build();
  if (!built.ok()) {
    std::cerr << "预览流校验失败。\n";
    window.close();
    return 1;
  }
  mediaflow::core::Flow flow = std::move(built.flow);

  mediaflow::core::TokenAdmission admission(2);
  mediaflow::core::FixedIntervalClock clock(options.fps);
  mediaflow::core::SerialExecutor control_executor(executor);
  mediaflow::core::Transport transport(control_executor);
  std::atomic<bool> stop = false;
  std::atomic<bool> flow_failed = false;
  std::atomic<std::uint64_t> presented = 0;
  std::mutex stop_mutex;
  std::condition_variable stop_signal;

  const auto play_started = std::chrono::steady_clock::now();

  std::thread driver([&] {
    mediaflow::core::TokenPump pump(
        admission, clock,
        [&](mediaflow::core::Token token, mediaflow::core::TokenAdmission::Slot slot) {
          const mediaflow::core::StageResult result =
              mediaflow::core::sync_wait(flow.execute(token));
          slot.release();
          if (result.status == mediaflow::core::StageStatus::ok) {
            ++presented;
          }
          if (result.status == mediaflow::core::StageStatus::failed && window.is_open()) {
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
      if (options.max_frames > 0 && presented.load() >= options.max_frames) {
        stop = true;
        stop_signal.notify_all();
        window.close();
        break;
      }
    }
    pump.stop();
    mediaflow::core::sync_wait(transport.stop(admission));
    admission.close();
  });

  const int window_result = window.run_message_loop();
  stop = true;
  stop_signal.notify_all();
  driver.join();
  const auto play_ended = std::chrono::steady_clock::now();
  const bool drained = admission.wait_for_drain(std::chrono::seconds(1));
  renderer.release_resources();
  const double seconds =
      std::chrono::duration_cast<std::chrono::duration<double>>(play_ended - play_started)
          .count();
  const double achieved_fps = seconds > 0 ? static_cast<double>(presented.load()) / seconds : 0.0;
  std::cout << "预览统计：呈现 " << presented.load() << " 帧，耗时 " << std::fixed
            << std::setprecision(1) << seconds * 1000.0 << " ms，平均 " << std::fixed
            << std::setprecision(2) << achieved_fps << " fps，画布 " << width << "x" << height
            << "。\n";
  if (flow_failed || !drained) {
    std::cerr << "预览驱动停止时发生错误或槽位泄漏。\n";
    return 1;
  }
  return window_result == -1 ? 1 : window_result;
}

int run_editor(const Options& options) {
  std::string draft_json;
  std::string resource_root;
  std::wstring title;

  if (has_json_suffix(options.input)) {
    draft_json = read_text_file(options.input);
    if (draft_json.empty()) {
      std::cerr << "无法读取草稿文件。\n";
      return 3;
    }
    const std::filesystem::path draft_path(options.input);
    resource_root = utf8_path(draft_path.parent_path());
    title = L"MediaFlow 桌面预览 - " + draft_path.filename().wstring();
  } else {
    const std::string media = utf8_path(options.input);
    const Expected<MediaProbe> probe = mediaflow::editor::probe_media(media);
    if (!probe) {
      std::cerr << "无法打开素材文件，请检查路径和容器格式。\n";
      return 3;
    }
    const MediaProbe& info = probe.value();
    const std::uint32_t width = options.width == 0 ? info.width : options.width;
    const std::uint32_t height = options.height == 0 ? info.height : options.height;
    // 容器未声明时长时给一个可播放的兜底，避免生成零长片段。
    const std::chrono::nanoseconds duration =
        info.duration > std::chrono::nanoseconds::zero() ? info.duration : std::chrono::seconds(10);
    draft_json = media_draft(utf8_path(std::filesystem::path(options.input).filename()), width,
                             height, duration);
    resource_root = utf8_path(std::filesystem::path(options.input).parent_path());
    title = L"MediaFlow 桌面预览 - " +
            std::filesystem::path(options.input).filename().wstring();
  }

  DesktopAssetOpener opener;
  Expected<std::unique_ptr<MediaFlowEditor>> created =
      MediaFlowEditor::create(EditorConfig{resource_root, &opener, options.fps});
  if (!created) {
    std::cerr << "无法创建编辑器。\n";
    return 1;
  }
  MediaFlowEditor& editor = *created.value();

  const Status loaded = editor.load(draft_json);
  if (!loaded.ok()) {
    std::cerr << "草稿加载失败。\n";
    return 4;
  }
  for (const std::string& warning : editor.warnings()) {
    std::cerr << "[草稿告警] " << warning << "\n";
  }
  if (editor.duration().count() <= 0) {
    std::cerr << "草稿没有可播放的视频片段。\n";
    return 4;
  }

  DesktopVideoSurface surface(
      DesktopSurfaceConfig{editor.canvas_width(), editor.canvas_height(), title});
  if (!surface.create().ok()) {
    std::cerr << "无法创建预览窗口。\n";
    return 1;
  }

  if (!editor.attach_surface(surface).ok()) {
    std::cerr << "无法创建播放器，素材可能已损坏或使用了不支持的编码。\n";
    surface.close();
    return 5;
  }
  MediaFlowPlayer& player = editor.player();
  if (!player.play().ok()) {
    std::cerr << "无法开始播放。\n";
    editor.detach_surface();
    surface.close();
    return 5;
  }

  // 键盘播控：Space 播放/续播，P 暂停，S 停止，←/→ 后退/前进 1s。
  surface.set_key_callback([&player](std::uint32_t key) {
    constexpr std::chrono::seconds kSeekStep{1};
    switch (key) {
      case VK_SPACE:
        player.play();
        break;
      case 'P':
        player.pause();
        break;
      case 'S':
        player.stop();
        break;
      case VK_LEFT:
        player.seek(std::max(std::chrono::nanoseconds::zero(),
                             player.snapshot().playhead - kSeekStep));
        break;
      case VK_RIGHT:
        player.seek(std::min(player.duration(), player.snapshot().playhead + kSeekStep));
        break;
      default:
        break;
    }
  });
  std::cout << "键盘播控：Space 播放/续播，P 暂停，S 停止，←/→ 后退/前进 1s。\n";

  const int window_result = surface.run_message_loop();
  const mediaflow::core::TransportSnapshot snapshot = player.snapshot();
  const std::uint64_t presented = surface.presented();
  // 关闭窗口后释放播放器：停驱动、排在途、回调输出面、销毁图。
  const Status released = editor.detach_surface();
  std::cout << "预览统计：呈现 " << presented << " 帧，画布 " << editor.canvas_width() << "x"
            << editor.canvas_height() << "，关闭时播放头 "
            << std::chrono::duration_cast<std::chrono::milliseconds>(snapshot.playhead).count()
            << "ms，播放器释放" << (released.ok() ? "已排空" : "失败") << "。\n";
  if (!released.ok()) {
    std::cerr << "播放器释放失败。\n";
    return 1;
  }
  return window_result == -1 ? 1 : window_result;
}

}  // namespace

int wmain(int argc, wchar_t** argv) {
  const std::optional<Options> options = parse_options(argc, argv);
  if (!options) {
    std::cerr << "用法：mediaflow_windows_preview <素材路径|草稿.json> [--fps <n>] [--size <宽x高>]\n"
                 "      mediaflow_windows_preview --test-pattern [--fps <n>] [--size <宽x高>]\n";
    return 2;
  }
  return options->test_pattern ? run_test_pattern(*options) : run_editor(*options);
}
