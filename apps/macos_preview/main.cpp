// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

// macOS 桌面播放测试：草稿或素材 → 编辑器 → AppKit 窗口。
//
// 媒体模式只负责把「素材路径」翻译成一份内建草稿（画布取素材尺寸），之后
// 尺寸、轨道装配、播放推进全部交给编辑器。

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <iterator>
#include <memory>
#include <mutex>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <thread>
#include <tuple>
#include <unordered_map>
#include <utility>
#include <vector>

#include "mediaflow/core/error.hpp"
#include "mediaflow/core/trace/metrics.hpp"
#include "mediaflow/draft/draft_asset.hpp"
#include "mediaflow/editor/editor.hpp"
#include "mediaflow/editor/media_probe.hpp"
#include "mediaflow/editor/player.hpp"
#include "mediaflow/platform/apple/apple_backends.hpp"
#include "mediaflow/platform/macos/cocoa_surface.hpp"
#include "mediaflow/platform/macos/coreaudio_output.hpp"

namespace {

using mediaflow::core::ErrorCode;
using mediaflow::core::Expected;
using mediaflow::core::Metrics;
using mediaflow::core::MetricsSink;
using mediaflow::core::PhaseSample;
using mediaflow::core::SourceId;
using mediaflow::core::Status;
using mediaflow::core::WaitPhase;
using mediaflow::draft::AssetOpener;
using mediaflow::editor::EditorConfig;
using mediaflow::editor::MediaFlowEditor;
using mediaflow::editor::MediaFlowPlayer;
using mediaflow::editor::MediaProbe;
using mediaflow::platform::macos::DesktopAudioOutput;
using mediaflow::platform::macos::DesktopKey;
using mediaflow::platform::macos::DesktopSurfaceConfig;
using mediaflow::platform::macos::DesktopVideoSurface;
using mediaflow::platform::macos::ProgressOverlay;
using mediaflow::platform::macos::ScrubPhase;

// 拖拽进度条专用异步合并控制器：
// AppKit 主线程高频触发 mouseDragged 时绝不阻塞事件循环，而是把中间位置合并为最新目标，
// 由独立线程串行调用 player.seek()，并记录每次 seek 耗时供进度条实时展示。
class ScrubController {
 public:
  ScrubController(MediaFlowPlayer& player, std::chrono::nanoseconds duration)
      : player_(player), duration_(duration) {
    worker_ = std::thread([this] { run(); });
  }

  ~ScrubController() { stop(); }

  ScrubController(const ScrubController&) = delete;
  ScrubController& operator=(const ScrubController&) = delete;

  void stop() {
    {
      std::lock_guard<std::mutex> lock(mu_);
      if (stopping_) {
        return;
      }
      stopping_ = true;
    }
    cv_.notify_all();
    if (worker_.joinable()) {
      worker_.join();
    }
  }

  void on_scrub(ScrubPhase phase, double fraction) {
    const double clamped = std::clamp(fraction, 0.0, 1.0);
    const auto target_ns = static_cast<std::int64_t>(
        std::llround(static_cast<double>(duration_.count()) * clamped));
    const std::chrono::nanoseconds target =
        std::clamp(std::chrono::nanoseconds{target_ns}, std::chrono::nanoseconds::zero(), duration_);

    {
      std::lock_guard<std::mutex> lock(mu_);
      if (stopping_) {
        return;
      }
      if (phase == ScrubPhase::begin) {
        if (!scrubbing_) {
          scrubbing_ = true;
          was_playing_ =
              (player_.snapshot().state == mediaflow::core::TransportState::playing);
          pause_needed_ = was_playing_;
        }
        pending_target_ = target;
        has_pending_ = true;
        finish_pending_ = false;
        preview_target_ns_.store(target.count(), std::memory_order_relaxed);
        dragging_flag_.store(true, std::memory_order_relaxed);
      } else if (phase == ScrubPhase::move) {
        pending_target_ = target;
        has_pending_ = true;
        preview_target_ns_.store(target.count(), std::memory_order_relaxed);
      } else {
        pending_target_ = target;
        has_pending_ = true;
        finish_pending_ = true;
        preview_target_ns_.store(target.count(), std::memory_order_relaxed);
        dragging_flag_.store(false, std::memory_order_relaxed);
      }
    }
    cv_.notify_one();
  }

  bool is_dragging() const noexcept { return dragging_flag_.load(std::memory_order_relaxed); }

  std::chrono::nanoseconds preview_target() const noexcept {
    return std::chrono::nanoseconds{preview_target_ns_.load(std::memory_order_relaxed)};
  }

  std::int64_t last_seek_us() const noexcept {
    return last_seek_us_.load(std::memory_order_relaxed);
  }

 private:
  void run() {
    std::unique_lock<std::mutex> lock(mu_);
    for (;;) {
      cv_.wait(lock, [this] {
        return stopping_ || pause_needed_ || has_pending_ || finish_pending_;
      });
      if (stopping_) {
        break;
      }
      if (pause_needed_) {
        pause_needed_ = false;
        lock.unlock();
        static_cast<void>(player_.pause());
        lock.lock();
        continue;
      }
      if (has_pending_) {
        const std::chrono::nanoseconds target = pending_target_;
        has_pending_ = false;
        lock.unlock();
        const auto started = std::chrono::steady_clock::now();
        static_cast<void>(player_.seek(target));
        const auto elapsed_us = std::chrono::duration_cast<std::chrono::microseconds>(
                                    std::chrono::steady_clock::now() - started)
                                    .count();
        last_seek_us_.store(elapsed_us, std::memory_order_relaxed);
        lock.lock();
        continue;
      }
      if (finish_pending_) {
        const bool resume = was_playing_;
        finish_pending_ = false;
        scrubbing_ = false;
        was_playing_ = false;
        lock.unlock();
        if (resume) {
          static_cast<void>(player_.play());
        }
        lock.lock();
      }
    }
  }

  MediaFlowPlayer& player_;
  std::chrono::nanoseconds duration_{0};
  std::mutex mu_;
  std::condition_variable cv_;
  std::thread worker_;
  bool stopping_ = false;
  bool scrubbing_ = false;
  bool was_playing_ = false;
  bool pause_needed_ = false;
  bool has_pending_ = false;
  bool finish_pending_ = false;
  std::chrono::nanoseconds pending_target_{0};
  std::atomic<bool> dragging_flag_{false};
  std::atomic<std::int64_t> preview_target_ns_{0};
  std::atomic<std::int64_t> last_seek_us_{-1};
};

// ---- 分 stage 耗时采集（每秒窗口聚合） ----

struct PhaseBucket {
  std::vector<std::int64_t> samples;  // nanoseconds

  void clear() { samples.clear(); }
  void add(std::int64_t ns) { samples.push_back(ns); }

  // 返回 {p50_ns, p95_ns, avg_ns}，单位 ns。空桶返回 {0,0,0}。
  std::tuple<std::int64_t, std::int64_t, std::int64_t> quantiles_ns() const {
    if (samples.empty()) return {0, 0, 0};
    std::vector<std::int64_t> sorted = samples;
    std::sort(sorted.begin(), sorted.end());
    auto pick = [&](double p) -> std::int64_t {
      if (sorted.size() == 1) return sorted[0];
      const double idx = p * static_cast<double>(sorted.size() - 1);
      const std::size_t lo = static_cast<std::size_t>(idx);
      const std::size_t hi = std::min(lo + 1, sorted.size() - 1);
      const double frac = idx - static_cast<double>(lo);
      return static_cast<std::int64_t>(static_cast<double>(sorted[lo]) * (1.0 - frac) +
                                       static_cast<double>(sorted[hi]) * frac);
    };
    std::int64_t sum = 0;
    for (auto v : sorted) sum += v;
    return {pick(0.5), pick(0.95), sum / static_cast<std::int64_t>(sorted.size())};
  }

  std::size_t count() const { return samples.size(); }
  bool empty() const { return samples.empty(); }
};

// 每秒窗口聚合：每个 stage 的 wall / upstream / present 分桶，
// 排他耗时 = wall - upstream（多 upstream 时是等待上游的总时间）。
class ConsoleMetricsSink final : public MetricsSink {
 public:
  void on_phase(const PhaseSample& sample) override {
    const std::lock_guard<std::mutex> lock(mu_);
    auto& bucket = current_[std::string(sample.stage)][phase_key(sample.phase)];
    bucket.add(sample.duration.count());
    if (!next_flush_.has_value()) {
      next_flush_ = std::chrono::steady_clock::now() + std::chrono::seconds(1);
    } else if (std::chrono::steady_clock::now() >= *next_flush_) {
      flush_locked();
      next_flush_ = std::chrono::steady_clock::now() + std::chrono::seconds(1);
    }
  }

  void flush() {
    const std::lock_guard<std::mutex> lock(mu_);
    flush_locked();
  }

 private:
  const char* phase_key(WaitPhase p) const {
    switch (p) {
      case WaitPhase::wall: return "wall";
      case WaitPhase::upstream: return "upstream";
      case WaitPhase::present: return "present";
      case WaitPhase::admit: return "admit";
    }
    return "?";
  }

  static std::string phase_label(const char* key) {
    if (std::string_view(key) == "wall") return "wall  (含上游等待)";
    if (std::string_view(key) == "upstream") return "upstream (等上游)";
    if (std::string_view(key) == "present") return "present (等上屏)";
    return std::string(key);
  }

  static double ns_to_ms(std::int64_t ns) { return static_cast<double>(ns) / 1'000'000.0; }

  void flush_locked() {
    if (current_.empty()) return;
    std::cout << "\n=== Stage 耗时 (最近 1s 窗口) ===\n";
    std::vector<std::string> stage_names;
    stage_names.reserve(current_.size());
    for (const auto& kv : current_) stage_names.push_back(kv.first);
    std::sort(stage_names.begin(), stage_names.end());

    for (const auto& stage_name : stage_names) {
      const auto& phases = current_[stage_name];
      PhaseBucket exclusive;
      if (auto wit = phases.find("wall"); wit != phases.end()) {
        exclusive.samples.reserve(wit->second.samples.size());
        if (auto up = phases.find("upstream"); up != phases.end()) {
          auto [w_p50, w_p95, w_avg] = wit->second.quantiles_ns();
          auto [u_p50, u_p95, u_avg] = up->second.quantiles_ns();
          exclusive.add(std::max<std::int64_t>(0, w_avg - u_avg));
          exclusive.add(std::max<std::int64_t>(0, w_p50 - u_p50));
          exclusive.add(std::max<std::int64_t>(0, w_p95 - u_p95));
        } else {
          exclusive = wit->second;
        }
      }

      std::cout << "[" << stage_name << "]\n";
      for (const auto& pk : {"wall", "upstream", "present"}) {
        auto it = phases.find(pk);
        if (it == phases.end() || it->second.empty()) continue;
        auto [p50, p95, avg] = it->second.quantiles_ns();
        std::cout << "  " << phase_label(pk) << " | n=" << it->second.count()
                  << " | p50=" << ns_to_ms(p50) << "ms"
                  << "  p95=" << ns_to_ms(p95) << "ms"
                  << "  avg=" << ns_to_ms(avg) << "ms\n";
      }
      if (!exclusive.empty()) {
        auto [p50, p95, avg] = exclusive.quantiles_ns();
        std::cout << "  EXCLUSIVE       | (wall - upstream 近似)"
                  << " | p50≈" << ns_to_ms(p50) << "ms"
                  << "  p95≈" << ns_to_ms(p95) << "ms"
                  << "  avg≈" << ns_to_ms(avg) << "ms\n";
      }
    }
    current_.clear();
    std::cout << "================================\n\n";
  }

  mutable std::mutex mu_;
  std::unordered_map<std::string, std::unordered_map<std::string, PhaseBucket>> current_;
  std::optional<std::chrono::steady_clock::time_point> next_flush_;
};

struct Options {
  std::uint32_t fps = 30;
  std::uint32_t width = 0;
  std::uint32_t height = 0;
  std::string input;
};

std::optional<std::pair<std::uint32_t, std::uint32_t>> parse_size(std::string_view value) {
  const std::size_t separator = value.find('x');
  if (separator == std::string_view::npos || separator == 0 || separator + 1 == value.size()) {
    return std::nullopt;
  }
  try {
    const auto width = std::stoul(std::string(value.substr(0, separator)));
    const auto height = std::stoul(std::string(value.substr(separator + 1)));
    if (width == 0 || height == 0 || width > 8192 || height > 8192) {
      return std::nullopt;
    }
    return std::pair<std::uint32_t, std::uint32_t>{static_cast<std::uint32_t>(width),
                                                   static_cast<std::uint32_t>(height)};
  } catch (...) {
    return std::nullopt;
  }
}

std::optional<Options> parse_options(int argc, char** argv) {
  Options options;
  for (int index = 1; index < argc; ++index) {
    const std::string_view argument = argv[index];
    if (argument == "--fps" && index + 1 < argc) {
      try {
        const unsigned long fps = std::stoul(argv[++index]);
        if (fps == 0 || fps > 240) {
          return std::nullopt;
        }
        options.fps = static_cast<std::uint32_t>(fps);
      } catch (...) {
        return std::nullopt;
      }
      continue;
    }
    if (argument == "--size" && index + 1 < argc) {
      const auto size = parse_size(argv[++index]);
      if (!size) {
        return std::nullopt;
      }
      options.width = size->first;
      options.height = size->second;
      continue;
    }
    if (!argument.empty() && argument.front() != '-' && options.input.empty()) {
      options.input = argv[index];
      continue;
    }
    return std::nullopt;
  }
  if (!options.input.empty()) {
    return options;
  }
  return std::nullopt;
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
  const auto end_ms = std::max<std::int64_t>(
      1, std::chrono::duration_cast<std::chrono::milliseconds>(duration).count());
  return std::string(R"json({"canvas":{"width":)json") + std::to_string(width) +
         R"json(,"height":)json" + std::to_string(height) +
         R"json(},"assets":[{"id":"a","path":")json" + file +
         R"json("}],"tracks":[{"id":"t1","kind":"video","clips":[{"type":"video",)json"
         R"json("asset":"a","timeline":{"start":0,"end":)json" +
         std::to_string(end_ms) + R"json(},"source":{"in":0,"out":)json" +
         std::to_string(end_ms) + R"json(}}]}]})json";
}

std::string pad_number(std::int64_t value, std::size_t width) {
  std::string text = std::to_string(value);
  if (text.size() < width) {
    text.insert(0, width - text.size(), '0');
  }
  return text;
}

// 毫秒读秒器：mm:ss.mmm，超过一小时显示 hh:mm:ss.mmm。
std::string format_timecode(std::chrono::nanoseconds position) {
  const std::int64_t total_ms =
      std::max<std::int64_t>(0, std::chrono::duration_cast<std::chrono::milliseconds>(position).count());
  const std::int64_t hours = total_ms / 3'600'000;
  const std::int64_t minutes = (total_ms / 60'000) % 60;
  const std::int64_t seconds = (total_ms / 1'000) % 60;
  const std::int64_t millis = total_ms % 1'000;
  std::string text;
  if (hours > 0) {
    text = pad_number(hours, 2) + ":";
  }
  return text + pad_number(minutes, 2) + ":" + pad_number(seconds, 2) + "." +
         pad_number(millis, 3);
}

bool has_json_suffix(const std::string& path) {
  std::string lower = path;
  for (char& character : lower) {
    character = static_cast<char>(std::tolower(static_cast<unsigned char>(character)));
  }
  return lower.size() >= 5 && lower.compare(lower.size() - 5, 5, ".json") == 0;
}

std::string read_text_file(const std::filesystem::path& path) {
  std::ifstream stream(path, std::ios::binary);
  if (!stream) {
    return {};
  }
  return std::string(std::istreambuf_iterator<char>(stream), std::istreambuf_iterator<char>());
}

std::string resolve_resource_root(const std::filesystem::path& file_path) {
  const std::filesystem::path parent = file_path.parent_path();
  return parent.empty() ? std::string(".") : utf8_path(parent);
}

int run_editor(const Options& options) {
  std::string draft_json;
  std::string resource_root;
  std::string title;

  const std::filesystem::path input_path(options.input);
  if (has_json_suffix(options.input)) {
    draft_json = read_text_file(input_path);
    if (draft_json.empty()) {
      std::cerr << "无法读取草稿文件。\n";
      return 3;
    }
    resource_root = resolve_resource_root(input_path);
    title = "MediaFlow 桌面预览 - " + utf8_path(input_path.filename());
  } else {
    const std::string media = utf8_path(input_path);
    const Expected<MediaProbe> probe = mediaflow::editor::probe_media(media);
    if (!probe) {
      std::cerr << "无法打开素材文件，请检查路径和容器格式。\n";
      return 3;
    }
    const MediaProbe& info = probe.value();
    const std::uint32_t width = options.width == 0 ? info.width : options.width;
    const std::uint32_t height = options.height == 0 ? info.height : options.height;
    const std::chrono::nanoseconds duration =
        info.duration > std::chrono::nanoseconds::zero() ? info.duration : std::chrono::seconds(10);
    draft_json = media_draft(utf8_path(input_path.filename()), width, height, duration);
    resource_root = resolve_resource_root(input_path);
    title = "MediaFlow 桌面预览 - " + utf8_path(input_path.filename());
  }

  DesktopAssetOpener opener;
  Expected<std::unique_ptr<MediaFlowEditor>> created =
      MediaFlowEditor::create(EditorConfig{resource_root, &opener});
  if (!created) {
    std::cerr << "无法创建编辑器。\n";
    return 1;
  }
  MediaFlowEditor& editor = *created.value();
  // 注册 Apple VideoToolbox 硬件视频解码器；不支持的码流由 VideoFlow 自动回落 FFmpeg 软解。
  static_cast<void>(mediaflow::platform::apple::register_apple_backends(editor.backends()));

  ConsoleMetricsSink metrics_sink;
  Metrics metrics(metrics_sink);
  editor.set_metrics(&metrics);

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

  DesktopAudioOutput audio_output;
  const mediaflow::editor::PlayerConfig player_config{mediaflow::core::RationalFps{options.fps, 1}};
  Status attached = editor.attach_surface(surface, &audio_output, player_config);
  if (!attached.ok() && attached.error() == ErrorCode::audio_failed) {
    std::cerr << "[音频告警] 无法打开默认 macOS 音频设备，降级为静音视频预览。\n";
    attached = editor.attach_surface(surface, nullptr, player_config);
  }
  if (!attached.ok()) {
    std::cerr << "无法创建播放器，素材可能已损坏或使用了不支持的编码。\n";
    surface.close();
    return 5;
  }
  MediaFlowPlayer& player = editor.player();
  const std::chrono::nanoseconds total_duration = editor.duration();
  ScrubController scrub_controller(player, total_duration);

  // 左上角毫秒读秒器：拖拽时实时显示目标位置，播放/暂停时显示当前播放头。
  surface.set_overlay_provider([&player, &scrub_controller] {
    const std::chrono::nanoseconds pos =
        scrub_controller.is_dragging() ? scrub_controller.preview_target()
                                       : player.snapshot().playhead;
    return format_timecode(pos);
  });

  // 底部进度条：显示实时进度、当前/总时长与最近一次 scrub seek 耗时，支持鼠标点击/拖动。
  surface.set_progress_provider([&player, &scrub_controller, total_duration] {
    ProgressOverlay overlay;
    const std::chrono::nanoseconds pos =
        scrub_controller.is_dragging() ? scrub_controller.preview_target()
                                       : player.snapshot().playhead;
    if (total_duration.count() > 0) {
      overlay.fraction = std::clamp(
          static_cast<double>(pos.count()) / static_cast<double>(total_duration.count()), 0.0, 1.0);
    }
    overlay.label = format_timecode(pos) + " / " + format_timecode(total_duration);
    const std::int64_t seek_us = scrub_controller.last_seek_us();
    if (seek_us >= 0) {
      std::ostringstream oss;
      oss << "  |  seek " << std::fixed << std::setprecision(1)
          << (static_cast<double>(seek_us) / 1000.0) << "ms";
      overlay.label += oss.str();
    }
    return overlay;
  });

  surface.set_scrub_callback([&scrub_controller](ScrubPhase phase, double fraction) {
    scrub_controller.on_scrub(phase, fraction);
  });

  if (!player.play().ok()) {
    std::cerr << "无法开始播放。\n";
    scrub_controller.stop();
    editor.detach_surface();
    surface.close();
    return 5;
  }

  // 键盘播控：Space 播放/暂停，S 停止并回到开头，R 回到开头，M 静音开关，←/→ 后退/前进 1s。
  bool muted = false;
  surface.set_key_callback([&player, &muted](DesktopKey key) {
    constexpr std::chrono::seconds kSeekStep{1};
    switch (key) {
      case DesktopKey::space:
        if (player.snapshot().state == mediaflow::core::TransportState::playing) {
          player.pause();
        } else {
          player.play();
        }
        break;
      case DesktopKey::r:
        player.seek(std::chrono::nanoseconds::zero());
        break;
      case DesktopKey::s:
        player.stop();
        player.seek(std::chrono::nanoseconds::zero());
        break;
      case DesktopKey::m:
        muted = !muted;
        player.set_mute(muted);
        std::cout << (muted ? "[音频] 已静音\n" : "[音频] 取消静音\n");
        break;
      case DesktopKey::left:
        player.seek(std::max(std::chrono::nanoseconds::zero(),
                             player.snapshot().playhead - kSeekStep));
        break;
      case DesktopKey::right:
        player.seek(std::min(player.duration(), player.snapshot().playhead + kSeekStep));
        break;
    }
  });
  std::cout
      << "操作说明：底部进度条可鼠标点击/拖动 Scrub；Space 播放/暂停，S 停止并回到开头，R 回到开头，M 静音开关，←/→ 后退/前进 1s。\n";

  const int window_result = surface.run_message_loop();
  scrub_controller.stop();
  const mediaflow::core::TransportSnapshot snapshot = player.snapshot();
  const std::uint64_t presented = surface.presented();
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

int main(int argc, char** argv) {
  const std::optional<Options> options = parse_options(argc, argv);
  if (!options) {
    std::cerr
        << "用法：mediaflow_macos_preview <素材路径|草稿.json> [--fps <n>] [--size <宽x高>]\n";
    return 2;
  }
  return run_editor(*options);
}
