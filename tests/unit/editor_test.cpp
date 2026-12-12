// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>

#include "mediaflow/core/coroutine/sync_wait.hpp"
#include "mediaflow/core/error.hpp"
#include "mediaflow/editor/editor.hpp"
#include "mediaflow/editor/editor_runtime.hpp"
#include "mediaflow/editor/player.hpp"
#include "mediaflow/editor/surface.hpp"
#include "mediaflow/editor/video_pipeline.hpp"
#include "mediaflow/hal/mock/mock_renderer.hpp"
#include "support/test_framework.hpp"

namespace {

using mediaflow::core::ErrorCode;
using mediaflow::core::Expected;
using mediaflow::core::SourceId;
using mediaflow::core::Status;
using mediaflow::core::TransportSnapshot;
using mediaflow::core::TransportState;
using mediaflow::draft::AssetOpener;
using mediaflow::editor::EditorConfig;
using mediaflow::editor::MediaFlowEditor;
using mediaflow::editor::MediaFlowPlayer;
using mediaflow::editor::SurfaceInfo;
using mediaflow::editor::VideoSurface;

class FakeOpener final : public AssetOpener {
 public:
  Expected<SourceId> open(std::string_view, std::string_view path) override {
    if (path.find("missing") != std::string_view::npos) {
      return ErrorCode::container_open_failed;
    }
    return SourceId{7};
  }
};

// mock 上下文按设计拒绝 CPU 缓冲导入；编辑器链路需要 CPU 上传能力，
// 这里只在测试内提供透传导入，其余行为仍委托给 mock。
class CpuTestContext final : public mediaflow::hal::IGpuContext {
 public:
  explicit CpuTestContext(mediaflow::hal::IGpuContext& inner) : inner_(inner) {}

  mediaflow::core::SerialExecutor& executor() noexcept override { return inner_.executor(); }

  mediaflow::core::FrameBufferPool& texture_pool(
      const mediaflow::hal::TextureDescriptor& descriptor) override {
    return inner_.texture_pool(descriptor);
  }

  Expected<mediaflow::hal::ImportedTexture> import_texture(
      const mediaflow::hal::ExternalTexture& external) override {
    if (external.kind != mediaflow::hal::TextureKind::cpu_buffer) {
      return inner_.import_texture(external);
    }
    if (external.native_handle == nullptr || !external.owner.valid()) {
      return ErrorCode::invalid_argument;
    }
    mediaflow::hal::ImportedTexture imported;
    imported.frame = external.owner;
    return imported;
  }

 private:
  mediaflow::hal::IGpuContext& inner_;
};

class CpuTestRenderer final : public mediaflow::hal::IRenderer,
                              public mediaflow::hal::ICompositorRenderer {
 public:
  mediaflow::hal::RendererCapabilities query_capabilities() const noexcept override {
    return mock_.query_capabilities();
  }

  Status configure(const mediaflow::hal::RendererConfig& config) override {
    if (const Status status = mock_.configure(config); !status.ok()) {
      return status;
    }
    config_ = config;
    configured_ = true;
    return {};
  }

  // 只产出空的输出纹理：本用例验证运输状态机，不关心像素。
  // 不保留图层帧，避免测试渲染器比图层缓冲池活得更久。
  mediaflow::core::Task<Expected<mediaflow::hal::RenderResult>> render(
      const mediaflow::hal::RenderRequest&, const mediaflow::core::VideoToken& token) override {
    if (token.cancelled()) {
      co_return ErrorCode::cancelled;
    }
    if (!configured_) {
      co_return ErrorCode::not_ready;
    }
    mediaflow::core::BufferHandle handle = context_.texture_pool(config_.output).acquire();
    if (!handle.valid()) {
      co_return ErrorCode::render_failed;
    }
    if (auto* texture = handle.as<mediaflow::hal::GpuTexture>(); texture != nullptr) {
      texture->color = config_.output_color;
      texture->completion_fence = 0;
    }
    mediaflow::hal::RenderResult result;
    result.frame = mediaflow::core::FrameRef(std::move(handle));
    co_return result;
  }

  std::chrono::nanoseconds latency() const noexcept override { return std::chrono::milliseconds(1); }

  mediaflow::hal::IGpuContext& context() noexcept override { return context_; }

  mediaflow::hal::ICompositorRenderer* compositor_renderer() noexcept override { return this; }

 private:
  mediaflow::hal::MockRenderer mock_;
  CpuTestContext context_{mock_.context()};
  mediaflow::hal::RendererConfig config_;
  bool configured_ = false;
};

class FakeSurface final : public VideoSurface {
 public:
  Status present(const mediaflow::core::VideoToken& token,
                 const mediaflow::core::FrameRef&) override {
    last_presented_ts_ns_.store(token.timeline_ts.count(), std::memory_order_release);
    presented_.fetch_add(1, std::memory_order_acq_rel);
    return {};
  }

  SurfaceInfo info() const override { return SurfaceInfo{640, 360}; }
  mediaflow::hal::IRenderer& renderer() noexcept override { return renderer_; }
  void on_pipeline_destroy() noexcept override { destroyed_.fetch_add(1, std::memory_order_acq_rel); }

  std::size_t presented() const noexcept { return presented_.load(std::memory_order_acquire); }
  std::size_t destroyed() const noexcept { return destroyed_.load(std::memory_order_acquire); }
  std::chrono::nanoseconds last_presented_ts() const noexcept {
    return std::chrono::nanoseconds{last_presented_ts_ns_.load(std::memory_order_acquire)};
  }

 private:
  CpuTestRenderer renderer_;
  std::atomic<std::size_t> presented_{0};
  std::atomic<std::size_t> destroyed_{0};
  std::atomic<std::int64_t> last_presented_ts_ns_{-1};
};

struct Fixture {
  explicit Fixture(std::string root) : config{std::move(root), &opener} {}

  FakeOpener opener;
  EditorConfig config;

  Expected<std::unique_ptr<MediaFlowEditor>> make() {
    return MediaFlowEditor::create(config);
  }
};

constexpr std::string_view kDraft = R"json({
  "version": 1,
  "canvas": {"width": 1280, "height": 720},
  "assets": [{"id": "a1", "path": "media/a.mp4"}],
  "tracks": [
    {"id": "t1", "kind": "video", "clips": [
      {"type": "video", "asset": "a1", "layer": 0,
       "timeline": {"start": 0, "end": 3000},
       "source": {"in": 0, "out": 3000},
       "attachments": [
         {"type": "transform",
          "scale": {"x": 1.0, "y": 1.0},
          "translate": {"x": 0.5, "y": 0.5}}
       ]}
    ]}
  ]
})json";

constexpr std::string_view kEmptyDraft = R"json({
  "canvas": {"width": 640, "height": 360},
  "tracks": []
})json";

constexpr std::string_view kEmptyDraftWide = R"json({
  "canvas": {"width": 800, "height": 450},
  "tracks": []
})json";

constexpr std::string_view kAudioOnlyDraft = R"json({
  "canvas": {"width": 640, "height": 360},
  "assets": [{"id": "a1", "path": "media/audio.mp4"}],
  "tracks": [
    {"id": "a1", "kind": "audio", "clips": [
      {"type": "audio", "asset": "a1",
       "timeline": {"start": 0, "end": 1000},
       "source": {"in": 0, "out": 1000}}
    ]}
  ]
})json";

bool has_warning(const MediaFlowEditor& editor, std::string_view needle) {
  for (const std::string& warning : editor.warnings()) {
    if (warning.find(needle) != std::string::npos) {
      return true;
    }
  }
  return false;
}

const char* media_path() {
  const char* path = std::getenv("MEDIAFLOW_TEST_MEDIA");
  return path == nullptr || *path == '\0' ? nullptr : path;
}

bool wait_until(MediaFlowPlayer& player,
                bool (*predicate)(const TransportSnapshot&),
                std::chrono::milliseconds timeout = std::chrono::seconds(5)) {
  const auto deadline = std::chrono::steady_clock::now() + timeout;
  while (std::chrono::steady_clock::now() < deadline) {
    if (predicate(player.snapshot())) {
      return true;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  return false;
}

bool playing_advanced(const TransportSnapshot& snapshot) {
  return snapshot.state == TransportState::playing && snapshot.playhead.count() > 0;
}

bool paused_at_end(const TransportSnapshot& snapshot) {
  return snapshot.state == TransportState::paused &&
         snapshot.playhead.count() == 1'000'000'000;
}

bool wrapped_to_start(const TransportSnapshot& snapshot) {
  return snapshot.state == TransportState::playing &&
         snapshot.playhead.count() < 500'000'000;
}

std::string clip_json(std::string_view asset, int duration_ms) {
  return std::string(R"json({"type":"video","asset":")json") + std::string(asset) +
         R"json(","timeline":{"start":0,"end":)json" + std::to_string(duration_ms) +
         R"json(},"source":{"in":0,"out":)json" + std::to_string(duration_ms) + R"json(}})json";
}

std::string media_draft(const std::string& file, int duration_ms) {
  return std::string(R"json({"canvas":{"width":320,"height":180},"assets":[{"id":"a","path":")json") +
         file + R"json("}],"tracks":[{"id":"t1","kind":"video","clips":[)json" +
         clip_json("a", duration_ms) + R"json(]}]})json";
}

std::string two_track_draft(const std::string& file, int duration_ms) {
  return std::string(R"json({"canvas":{"width":320,"height":180},"assets":[{"id":"a","path":")json") +
         file + R"json("}],"tracks":[)json" +
         R"json({"id":"t1","kind":"video","clips":[)json" + clip_json("a", duration_ms) +
         R"json(]},{"id":"t2","kind":"video","clips":[)json" + clip_json("a", duration_ms) +
         R"json(]}]})json";
}

}  // namespace

TEST(Editor, LoadsDraftAndExposesCanvas) {
  Fixture fixture{"/project"};
  auto created = fixture.make();
  ASSERT_TRUE(created.has_value());
  MediaFlowEditor& editor = *created.value();

  EXPECT_FALSE(editor.loaded());
  EXPECT_EQ(editor.duration().count(), static_cast<std::int64_t>(0));

  ASSERT_TRUE(editor.load(kDraft).ok());
  EXPECT_TRUE(editor.loaded());
  EXPECT_EQ(editor.canvas_width(), std::uint32_t{1280});
  EXPECT_EQ(editor.canvas_height(), std::uint32_t{720});
  EXPECT_EQ(editor.duration().count(), static_cast<std::int64_t>(3'000'000'000));
  ASSERT_EQ(editor.track_order().size(), static_cast<std::size_t>(1));
  EXPECT_TRUE(editor.warnings().empty());

  // 变换按画布换算：translate 0.5 -> 640 像素。
  const auto params = editor.effect_params().acquire();
  ASSERT_TRUE(params != nullptr);
  ASSERT_EQ(params->size(), static_cast<std::size_t>(1));
  const mediaflow::core::LayerTransform* transform =
      params->find(editor.track_order().front(), mediaflow::core::ClipId{1});
  ASSERT_TRUE(transform != nullptr);
  EXPECT_NEAR(transform->translate_x, 640.0, 1e-6);
  EXPECT_NEAR(transform->translate_y, 360.0, 1e-6);
}

TEST(Editor, PlayerContentProvidesVideoTrackView) {
  mediaflow::editor::PlayerContent content;
  mediaflow::core::Clip video;
  video.id = 1;
  video.track = 11;
  video.source = 7;
  video.source_out = std::chrono::seconds(1);
  ASSERT_TRUE(content.timeline.add_clip(video).ok());

  mediaflow::core::Clip audio = video;
  audio.id = 2;
  audio.track = 22;
  ASSERT_TRUE(content.timeline.add_clip(audio).ok());
  content.track_kinds.emplace(audio.track, mediaflow::editor::TrackKind::audio);

  const mediaflow::core::Timeline video_timeline = content.video_timeline();
  ASSERT_EQ(video_timeline.clips().size(), std::size_t{1});
  EXPECT_EQ(video_timeline.clips().front().id, mediaflow::core::ClipId{1});
  EXPECT_EQ(content.timeline.clips().size(), std::size_t{2});
  EXPECT_TRUE(content.track_kind(video.track) == mediaflow::editor::TrackKind::video);
  EXPECT_TRUE(content.track_kind(audio.track) == mediaflow::editor::TrackKind::audio);

  content.timeline = mediaflow::core::Timeline{};
  ASSERT_TRUE(content.timeline.add_clip(video).ok());
  EXPECT_EQ(content.video_timeline().clips().size(), std::size_t{1});
}

TEST(Editor, LoadFailureKeepsPreviousContent) {
  Fixture fixture{"/project"};
  auto created = fixture.make();
  ASSERT_TRUE(created.has_value());
  MediaFlowEditor& editor = *created.value();
  ASSERT_TRUE(editor.load(kDraft).ok());

  const Status failed = editor.load("{ not json");
  EXPECT_FALSE(failed.ok());
  EXPECT_EQ(failed.error(), ErrorCode::invalid_argument);
  EXPECT_EQ(editor.canvas_width(), std::uint32_t{1280});
  EXPECT_EQ(editor.canvas_height(), std::uint32_t{720});
  EXPECT_EQ(editor.duration().count(), static_cast<std::int64_t>(3'000'000'000));
  ASSERT_EQ(editor.track_order().size(), static_cast<std::size_t>(1));
}

TEST(Editor, MissingAssetKeepsClipOffline) {
  Fixture fixture{"/project"};
  auto created = fixture.make();
  ASSERT_TRUE(created.has_value());
  MediaFlowEditor& editor = *created.value();

  constexpr std::string_view draft = R"json({
    "canvas": {"width": 640, "height": 360},
    "assets": [{"id": "a1", "path": "missing.mp4"}],
    "tracks": [
      {"id": "t1", "kind": "video", "clips": [
        {"type": "video", "asset": "a1",
         "timeline": {"start": 0, "end": 1000},
         "source": {"in": 0, "out": 1000}}
      ]}
    ]
  })json";
  ASSERT_TRUE(editor.load(draft).ok());
  EXPECT_TRUE(has_warning(editor, "unavailable"));
  // 素材缺失不影响时间线时长：草稿仍可播放，该段按无素材输出。
  EXPECT_EQ(editor.duration().count(), static_cast<std::int64_t>(1'000'000'000));
  EXPECT_EQ(editor.canvas_width(), std::uint32_t{640});

  // 纯视频输入仍只创建既有视频图和输出面，不额外装配空音频参与者。
  FakeSurface surface;
  ASSERT_TRUE(editor.attach_surface(surface).ok());
  MediaFlowPlayer& player = editor.player();
  ASSERT_TRUE(player.play().ok());
  ASSERT_TRUE(player.stop().ok());
  ASSERT_TRUE(player.stop().ok());
  ASSERT_TRUE(editor.detach_surface().ok());
  EXPECT_EQ(surface.destroyed(), std::size_t{1});
}

TEST(EditorVideoPipeline, MixedContentDoesNotBuildAudioChain) {
  mediaflow::editor::EditorRuntime runtime{30};
  FakeSurface surface;
  mediaflow::editor::VideoPipeline flow(runtime, surface);

  mediaflow::editor::PlayerContent content;
  content.canvas_width = 640;
  content.canvas_height = 360;
  content.sources.emplace(7, mediaflow::editor::SourceEntry{"audio-only.mp4"});
  mediaflow::core::Clip video;
  video.id = 1;
  video.track = 11;
  video.source = 7;
  video.source_out = std::chrono::seconds(1);
  video.offline = true;
  ASSERT_TRUE(content.timeline.add_clip(video).ok());
  mediaflow::core::Clip audio = video;
  audio.id = 2;
  audio.track = 22;
  audio.offline = false;
  ASSERT_TRUE(content.timeline.add_clip(audio).ok());
  content.track_kinds.emplace(audio.track, mediaflow::editor::TrackKind::audio);

  const mediaflow::editor::VideoCompileResult compiled = flow.compile(content);
  ASSERT_TRUE(compiled.ok());
  EXPECT_EQ(compiled.created_tracks, std::size_t{0});
  EXPECT_TRUE(compiled.tracks.empty());
  EXPECT_TRUE(flow.sink() != nullptr);
}

TEST(EditorVideoPipeline, RepeatedCompileFailedAssemblyAndShutdownAreSafe) {
  mediaflow::editor::EditorRuntime runtime{30};
  FakeSurface surface;
  mediaflow::editor::VideoPipeline flow(runtime, surface);

  mediaflow::editor::PlayerContent empty;
  empty.canvas_width = 640;
  empty.canvas_height = 360;
  ASSERT_TRUE(flow.compile(empty).ok());
  mediaflow::core::PreviewSink* sink = flow.sink();
  ASSERT_TRUE(sink != nullptr);
  ASSERT_TRUE(flow.compile(empty).ok());
  EXPECT_EQ(flow.sink(), sink);

  mediaflow::editor::PlayerContent invalid = empty;
  invalid.sources.emplace(7, mediaflow::editor::SourceEntry{"definitely-missing.mp4"});
  mediaflow::core::Clip clip;
  clip.id = 1;
  clip.track = 11;
  clip.source = 7;
  clip.source_out = std::chrono::seconds(1);
  ASSERT_TRUE(invalid.timeline.add_clip(clip).ok());
  EXPECT_FALSE(flow.compile(invalid).ok());

  // 失败装配不留下半初始化 TrackRuntime，修复输入后可重新编译并安全拆除。
  ASSERT_TRUE(flow.compile(empty).ok());
  ASSERT_TRUE(flow.sink() != nullptr);
  flow.shutdown();
  flow.shutdown();
  EXPECT_TRUE(flow.sink() == nullptr);
}

TEST(EditorPlayer, AttachRequiresLoadedDraft) {
  Fixture fixture{""};
  auto created = fixture.make();
  ASSERT_TRUE(created.has_value());
  MediaFlowEditor& editor = *created.value();
  FakeSurface surface;

  const Status attached = editor.attach_surface(surface);
  EXPECT_FALSE(attached.ok());
  EXPECT_EQ(attached.error(), ErrorCode::not_ready);
  EXPECT_FALSE(editor.surface_attached());
}

TEST(EditorPlayer, AudioOnlyDraftDoesNotBuildVideoSource) {
  FakeSurface surface;
  Fixture fixture{"/project"};
  auto created = fixture.make();
  ASSERT_TRUE(created.has_value());
  MediaFlowEditor& editor = *created.value();
  ASSERT_TRUE(editor.load(kAudioOnlyDraft).ok());

  // 音频轨被过滤；FakeOpener 的伪路径不会被视频 reader 再次打开。
  ASSERT_TRUE(editor.attach_surface(surface).ok());
  EXPECT_TRUE(editor.surface_attached());
  ASSERT_TRUE(editor.detach_surface().ok());
  EXPECT_EQ(surface.destroyed(), std::size_t{1});
}

TEST(EditorPlayer, SinglePlayerLifecycle) {
  // 输出面必须比播放器（进而比编辑器）存活更久。
  FakeSurface surface;
  Fixture fixture{""};
  auto created = fixture.make();
  ASSERT_TRUE(created.has_value());
  MediaFlowEditor& editor = *created.value();
  ASSERT_TRUE(editor.load(kEmptyDraft).ok());

  ASSERT_TRUE(editor.attach_surface(surface).ok());
  EXPECT_TRUE(editor.surface_attached());
  MediaFlowPlayer& player = editor.player();

  const Status second = editor.attach_surface(surface);
  EXPECT_FALSE(second.ok());
  EXPECT_EQ(second.error(), ErrorCode::invalid_argument);

  // 音频占位：调用成功且不改变播放状态与代次（不触发 Source barrier）。
  const TransportSnapshot before = player.snapshot();
  EXPECT_TRUE(player.set_volume(0.5F).ok());
  EXPECT_TRUE(player.set_mute(true).ok());
  const TransportSnapshot after = player.snapshot();
  EXPECT_EQ(after.playhead.count(), before.playhead.count());
  EXPECT_EQ(after.epoch, before.epoch);
  EXPECT_TRUE(after.state == before.state);

  ASSERT_TRUE(editor.detach_surface().ok());
  EXPECT_FALSE(editor.surface_attached());

  ASSERT_TRUE(editor.attach_surface(surface).ok());
  const TransportSnapshot snapshot = editor.player().snapshot();
  EXPECT_EQ(snapshot.playhead.count(), static_cast<std::int64_t>(0));
  EXPECT_TRUE(snapshot.state == TransportState::stopped);

  // 编辑器是草稿更新的主体：附着状态下 load 增量更新内容，面板保持可用。
  ASSERT_TRUE(editor.load(kEmptyDraftWide).ok());
  EXPECT_EQ(editor.canvas_width(), std::uint32_t{800});
  EXPECT_EQ(editor.canvas_height(), std::uint32_t{450});
  EXPECT_TRUE(editor.surface_attached());
  EXPECT_EQ(editor.player().snapshot().playhead.count(), static_cast<std::int64_t>(0));
}

TEST(EditorPlayer, TransportStateMachine) {
  const char* media = media_path();
  if (media == nullptr) {
    std::fprintf(stderr, "    skipped: MEDIAFLOW_TEST_MEDIA not set\n");
    return;
  }

  const std::filesystem::path path(media);
  const std::u8string root_utf8 = path.parent_path().u8string();
  const std::u8string file_utf8 = path.filename().u8string();
  // 输出面必须比播放器（进而比编辑器）存活更久。
  FakeSurface surface;
  Fixture fixture{std::string(root_utf8.begin(), root_utf8.end())};

  auto created = fixture.make();
  ASSERT_TRUE(created.has_value());
  MediaFlowEditor& editor = *created.value();
  ASSERT_TRUE(editor.load(media_draft(std::string(file_utf8.begin(), file_utf8.end()), 1000)).ok());

  ASSERT_TRUE(editor.attach_surface(surface).ok());
  MediaFlowPlayer& player = editor.player();

  ASSERT_TRUE(player.play().ok());
  ASSERT_TRUE(wait_until(player, &playing_advanced));

  ASSERT_TRUE(player.pause().ok());
  const TransportSnapshot paused = player.snapshot();
  EXPECT_TRUE(paused.state == TransportState::paused);
  EXPECT_TRUE(paused.playhead.count() > 0);
  std::this_thread::sleep_for(std::chrono::milliseconds(150));
  EXPECT_EQ(player.snapshot().playhead.count(), paused.playhead.count());

  // 恢复播放不伪造 seek 代次：barrier 与 Source 都不应被重新定位。
  ASSERT_TRUE(player.play().ok());
  EXPECT_EQ(player.snapshot().epoch, paused.epoch);
  ASSERT_TRUE(player.pause().ok());

  // 暂停态定位：播放头移动并刷新一帧（呈现计数增长）。
  const std::size_t before_seek = surface.presented();
  ASSERT_TRUE(player.seek(std::chrono::milliseconds(500)).ok());
  EXPECT_EQ(player.snapshot().playhead.count(), static_cast<std::int64_t>(500'000'000));
  EXPECT_TRUE(player.snapshot().state == TransportState::paused);
  EXPECT_TRUE(surface.presented() > before_seek);

  // 停止：归零且不再播放。
  ASSERT_TRUE(player.stop().ok());
  const TransportSnapshot stopped = player.snapshot();
  EXPECT_TRUE(stopped.state == TransportState::stopped);
  EXPECT_EQ(stopped.playhead.count(), static_cast<std::int64_t>(0));

  // 自然结束：停在尾部并暂停。
  ASSERT_TRUE(player.seek(std::chrono::milliseconds(900)).ok());
  ASSERT_TRUE(player.play().ok());
  ASSERT_TRUE(wait_until(player, &paused_at_end));

  // 尾部再次播放：从零重新开始。
  ASSERT_TRUE(player.play().ok());
  ASSERT_TRUE(wait_until(player, &wrapped_to_start));
  ASSERT_TRUE(player.pause().ok());

  // 定位越界收敛到 [0, 时长]。
  ASSERT_TRUE(player.seek(std::chrono::milliseconds(-100)).ok());
  EXPECT_EQ(player.snapshot().playhead.count(), static_cast<std::int64_t>(0));
  ASSERT_TRUE(player.seek(std::chrono::seconds(5)).ok());
  EXPECT_EQ(player.snapshot().playhead.count(), static_cast<std::int64_t>(1'000'000'000));

  // 循环：到尾部归零并保持播放。
  ASSERT_TRUE(player.set_loop(true).ok());
  ASSERT_TRUE(player.seek(std::chrono::milliseconds(900)).ok());
  ASSERT_TRUE(player.play().ok());
  ASSERT_TRUE(wait_until(player, &wrapped_to_start));
  EXPECT_TRUE(player.pause().ok());

  EXPECT_TRUE(editor.detach_surface().ok());
  EXPECT_EQ(surface.destroyed(), std::size_t{1});
}

TEST(EditorPlayer, TwoTracksShareSource) {
  const char* media = media_path();
  if (media == nullptr) {
    std::fprintf(stderr, "    skipped: MEDIAFLOW_TEST_MEDIA not set\n");
    return;
  }

  const std::filesystem::path path(media);
  const std::u8string root_utf8 = path.parent_path().u8string();
  const std::u8string file_utf8 = path.filename().u8string();
  FakeSurface surface;
  Fixture fixture{std::string(root_utf8.begin(), root_utf8.end())};

  auto created = fixture.make();
  ASSERT_TRUE(created.has_value());
  MediaFlowEditor& editor = *created.value();
  ASSERT_TRUE(
      editor.load(two_track_draft(std::string(file_utf8.begin(), file_utf8.end()), 1000)).ok());
  ASSERT_EQ(editor.track_order().size(), static_cast<std::size_t>(2));

  // 两条链各持独立读取源与解码器：同素材并行推进应持续出帧。
  ASSERT_TRUE(editor.attach_surface(surface).ok());
  MediaFlowPlayer& player = editor.player();
  ASSERT_TRUE(player.play().ok());
  ASSERT_TRUE(wait_until(player, &playing_advanced));
  ASSERT_TRUE(wait_until(player, [](const TransportSnapshot& snapshot) {
    return snapshot.state == TransportState::playing && snapshot.playhead.count() > 300'000'000;
  }));
  EXPECT_TRUE(surface.presented() > 0);

  ASSERT_TRUE(player.stop().ok());
  EXPECT_EQ(player.snapshot().playhead.count(), static_cast<std::int64_t>(0));
  EXPECT_TRUE(editor.detach_surface().ok());
}

namespace {

// 可控阻塞闸门：模拟极端卡死的渲染器/驱动，用于验证停机排空超时不会强拆 UAF。
struct RenderBlockGate {
  std::mutex mutex;
  std::condition_variable cv;
  bool armed = false;
  bool entered = false;
  bool released = false;
  std::atomic<std::size_t> on_pipeline_destroy_calls{0};
  std::atomic<bool> surface_alive{false};
  std::mutex destruct_mutex;
  std::condition_variable destruct_cv;
  bool surface_destructed = false;

  void arm() {
    std::lock_guard<std::mutex> lock(mutex);
    armed = true;
    entered = false;
    released = false;
  }

  void block_if_armed() {
    std::unique_lock<std::mutex> lock(mutex);
    if (!armed) {
      return;
    }
    entered = true;
    cv.notify_all();
    cv.wait(lock, [this] { return released; });
  }

  bool wait_entered(std::chrono::milliseconds timeout = std::chrono::seconds(3)) {
    std::unique_lock<std::mutex> lock(mutex);
    return cv.wait_for(lock, timeout, [this] { return entered; });
  }

  void release() {
    {
      std::lock_guard<std::mutex> lock(mutex);
      armed = false;
      released = true;
    }
    cv.notify_all();
  }

  void mark_surface_destructed() {
    surface_alive.store(false, std::memory_order_release);
    {
      std::lock_guard<std::mutex> lock(destruct_mutex);
      surface_destructed = true;
    }
    destruct_cv.notify_all();
  }

  bool wait_surface_destructed(std::chrono::milliseconds timeout = std::chrono::seconds(3)) {
    std::unique_lock<std::mutex> lock(destruct_mutex);
    return destruct_cv.wait_for(lock, timeout, [this] { return surface_destructed; });
  }
};

class BlockingRenderer final : public mediaflow::hal::IRenderer,
                               public mediaflow::hal::ICompositorRenderer {
 public:
  explicit BlockingRenderer(std::shared_ptr<RenderBlockGate> gate) : gate_(std::move(gate)) {}

  mediaflow::hal::RendererCapabilities query_capabilities() const noexcept override {
    return inner_.query_capabilities();
  }

  Status configure(const mediaflow::hal::RendererConfig& config) override {
    return inner_.configure(config);
  }

  mediaflow::core::Task<Expected<mediaflow::hal::RenderResult>> render(
      const mediaflow::hal::RenderRequest& request,
      const mediaflow::core::VideoToken& token) override {
    gate_->block_if_armed();
    co_return co_await inner_.render(request, token);
  }

  std::chrono::nanoseconds latency() const noexcept override { return inner_.latency(); }
  mediaflow::hal::IGpuContext& context() noexcept override { return inner_.context(); }
  mediaflow::hal::ICompositorRenderer* compositor_renderer() noexcept override { return this; }

 private:
  std::shared_ptr<RenderBlockGate> gate_;
  CpuTestRenderer inner_;
};

class BlockingSurface final : public VideoSurface {
 public:
  explicit BlockingSurface(std::shared_ptr<RenderBlockGate> gate)
      : gate_(std::move(gate)), renderer_(gate_) {
    gate_->surface_alive.store(true, std::memory_order_release);
  }

  ~BlockingSurface() override { gate_->mark_surface_destructed(); }

  Status present(const mediaflow::core::VideoToken&, const mediaflow::core::FrameRef&) override {
    presented_.fetch_add(1, std::memory_order_relaxed);
    return {};
  }

  SurfaceInfo info() const override { return SurfaceInfo{640, 360}; }
  mediaflow::hal::IRenderer& renderer() noexcept override { return renderer_; }

  void on_pipeline_destroy() noexcept override {
    gate_->on_pipeline_destroy_calls.fetch_add(1, std::memory_order_acq_rel);
  }

  std::size_t presented() const noexcept { return presented_.load(std::memory_order_relaxed); }

 private:
  std::shared_ptr<RenderBlockGate> gate_;
  BlockingRenderer renderer_;
  std::atomic<std::size_t> presented_{0};
};

std::optional<std::filesystem::path> resolve_repo_media() {
  if (const char* env = media_path(); env != nullptr && std::filesystem::exists(env)) {
    return std::filesystem::path(env);
  }
  const std::filesystem::path candidates[] = {
      std::filesystem::path("tests/data/media/clip-a.mp4"),
      std::filesystem::path("../tests/data/media/clip-a.mp4"),
      std::filesystem::path("../../tests/data/media/clip-a.mp4"),
  };
  for (const auto& candidate : candidates) {
    if (std::filesystem::exists(candidate)) {
      return std::filesystem::absolute(candidate);
    }
  }
  return std::nullopt;
}

}  // namespace

TEST(EditorPlayer, DetachTimeoutReapsSafelyOnBlockedRender) {
  const std::optional<std::filesystem::path> media = resolve_repo_media();
  ASSERT_TRUE(media.has_value());
  const std::u8string root_utf8 = media->parent_path().u8string();
  const std::u8string file_utf8 = media->filename().u8string();

  auto gate = std::make_shared<RenderBlockGate>();
  auto surface = std::make_shared<BlockingSurface>(gate);

  FakeOpener opener;
  EditorConfig config;
  config.resource_root = std::string(root_utf8.begin(), root_utf8.end());
  config.asset_opener = &opener;
  config.drain_timeout = std::chrono::milliseconds(80);
  config.refresh_timeout = std::chrono::milliseconds(80);

  auto created = MediaFlowEditor::create(config);
  ASSERT_TRUE(created.has_value());
  std::unique_ptr<MediaFlowEditor> editor = std::move(created).value();
  ASSERT_TRUE(editor->load(media_draft(std::string(file_utf8.begin(), file_utf8.end()), 1000)).ok());
  ASSERT_TRUE(editor->attach_surface(surface).ok());

  gate->arm();
  ASSERT_TRUE(editor->player().play().ok());
  ASSERT_TRUE(gate->wait_entered());

  // 渲染器卡死超过 drain_timeout：detach_surface 必须快速返回 timeout，
  // 且绝不能在在途协程尚未退出前调用 on_pipeline_destroy 强拆图。
  const Status detached = editor->detach_surface();
  EXPECT_TRUE(detached.error() == ErrorCode::timeout);
  EXPECT_FALSE(editor->surface_attached());
  EXPECT_EQ(gate->on_pipeline_destroy_calls.load(std::memory_order_acquire), std::size_t{0});

  // 宿主立即释放编辑器与输出面的强引用：后台收尸线程应继续保活直到渲染线程返回。
  editor.reset();
  surface.reset();
  EXPECT_TRUE(gate->surface_alive.load(std::memory_order_acquire));

  // 放行卡死的渲染器：后台收尸线程在在途归零后安全执行 on_pipeline_destroy 并析构输出面。
  gate->release();
  ASSERT_TRUE(gate->wait_surface_destructed());
  EXPECT_EQ(gate->on_pipeline_destroy_calls.load(std::memory_order_acquire), std::size_t{1});
}

TEST(EditorPlayer, RefreshFrameTimeoutTrackedAndReapedSafely) {
  const std::optional<std::filesystem::path> media = resolve_repo_media();
  ASSERT_TRUE(media.has_value());
  const std::u8string root_utf8 = media->parent_path().u8string();
  const std::u8string file_utf8 = media->filename().u8string();

  auto gate = std::make_shared<RenderBlockGate>();
  auto surface = std::make_shared<BlockingSurface>(gate);

  FakeOpener opener;
  EditorConfig config;
  config.resource_root = std::string(root_utf8.begin(), root_utf8.end());
  config.asset_opener = &opener;
  config.drain_timeout = std::chrono::milliseconds(80);
  config.refresh_timeout = std::chrono::milliseconds(80);

  auto created = MediaFlowEditor::create(config);
  ASSERT_TRUE(created.has_value());
  std::unique_ptr<MediaFlowEditor> editor = std::move(created).value();
  ASSERT_TRUE(editor->load(media_draft(std::string(file_utf8.begin(), file_utf8.end()), 1000)).ok());
  ASSERT_TRUE(editor->attach_surface(surface).ok());

  // 先进入暂停态，再武装阻塞闸门触发暂停态 seek 的单帧刷新（run_refresh）。
  ASSERT_TRUE(editor->player().play().ok());
  ASSERT_TRUE(editor->player().pause().ok());

  gate->arm();
  const Status sought = editor->player().seek(std::chrono::milliseconds(500));
  EXPECT_TRUE(sought.error() == ErrorCode::timeout);
  ASSERT_TRUE(gate->wait_entered());

  // run_refresh 已纳入统一在途计数：立刻 detach 不得 0ms 强拆，而是超时转交后台收尸。
  const Status detached = editor->detach_surface();
  EXPECT_TRUE(detached.error() == ErrorCode::timeout);
  EXPECT_EQ(gate->on_pipeline_destroy_calls.load(std::memory_order_acquire), std::size_t{0});

  editor.reset();
  surface.reset();
  EXPECT_TRUE(gate->surface_alive.load(std::memory_order_acquire));

  gate->release();
  ASSERT_TRUE(gate->wait_surface_destructed());
  EXPECT_EQ(gate->on_pipeline_destroy_calls.load(std::memory_order_acquire), std::size_t{1});
}

TEST(EditorPlayer, SeekAndRebuildFailWithTimeoutWhenDrainBlocked) {
  const std::optional<std::filesystem::path> media = resolve_repo_media();
  ASSERT_TRUE(media.has_value());
  const std::u8string root_utf8 = media->parent_path().u8string();
  const std::u8string file_utf8 = media->filename().u8string();

  auto gate = std::make_shared<RenderBlockGate>();
  auto surface = std::make_shared<BlockingSurface>(gate);

  FakeOpener opener;
  EditorConfig config;
  config.resource_root = std::string(root_utf8.begin(), root_utf8.end());
  config.asset_opener = &opener;
  config.drain_timeout = std::chrono::milliseconds(80);
  config.refresh_timeout = std::chrono::milliseconds(80);

  auto created = MediaFlowEditor::create(config);
  ASSERT_TRUE(created.has_value());
  MediaFlowEditor& editor = *created.value();
  ASSERT_TRUE(editor.load(media_draft(std::string(file_utf8.begin(), file_utf8.end()), 1000)).ok());
  ASSERT_TRUE(editor.attach_surface(surface).ok());

  gate->arm();
  ASSERT_TRUE(editor.player().play().ok());
  ASSERT_TRUE(gate->wait_entered());

  // 在途帧卡死时，seek 必须返回 timeout 而不得在旧协程活着时操作底层 Reader。
  EXPECT_TRUE(editor.player().seek(std::chrono::milliseconds(300)).error() == ErrorCode::timeout);

  // 同理，load 触发 do_rebuild 排空超时时必须拒绝重建并保持旧草稿画布不变。
  EXPECT_TRUE(editor.load(kEmptyDraftWide).error() == ErrorCode::timeout);
  EXPECT_EQ(editor.canvas_width(), std::uint32_t{320});

  // 放行旧帧后，重建与正常同步拆除全部恢复成功。
  gate->release();
  ASSERT_TRUE(editor.load(kEmptyDraftWide).ok());
  EXPECT_EQ(editor.canvas_width(), std::uint32_t{800});
  EXPECT_TRUE(editor.detach_surface().ok());
  EXPECT_EQ(gate->on_pipeline_destroy_calls.load(std::memory_order_acquire), std::size_t{1});
}

TEST(EditorPlayer, StopAndStoppedSeekRefreshDisplayedFrame) {
  const std::optional<std::filesystem::path> media = resolve_repo_media();
  ASSERT_TRUE(media.has_value());
  const std::u8string root_utf8 = media->parent_path().u8string();
  const std::u8string file_utf8 = media->filename().u8string();

  FakeSurface surface;
  Fixture fixture{std::string(root_utf8.begin(), root_utf8.end())};
  auto created = fixture.make();
  ASSERT_TRUE(created.has_value());
  MediaFlowEditor& editor = *created.value();
  ASSERT_TRUE(editor.load(media_draft(std::string(file_utf8.begin(), file_utf8.end()), 1000)).ok());
  ASSERT_TRUE(editor.attach_surface(surface).ok());
  MediaFlowPlayer& player = editor.player();

  // 先播放推进一段并暂停冻结呈现，确保当前画面不在开头且无在途上屏竞争。
  ASSERT_TRUE(player.play().ok());
  ASSERT_TRUE(wait_until(player, [](const TransportSnapshot& snapshot) {
    return snapshot.state == TransportState::playing && snapshot.playhead.count() >= 150'000'000;
  }));
  ASSERT_TRUE(player.pause().ok());
  EXPECT_TRUE(surface.last_presented_ts().count() > 0);

  // stop 只负责停播、排空与状态归零，不主动解码刷新画面。
  const std::size_t before_stop = surface.presented();
  const std::chrono::nanoseconds ts_before_stop = surface.last_presented_ts();
  ASSERT_TRUE(player.stop().ok());
  EXPECT_TRUE(player.snapshot().state == TransportState::stopped);
  EXPECT_EQ(player.snapshot().playhead.count(), static_cast<std::int64_t>(0));
  EXPECT_EQ(surface.presented(), before_stop);
  EXPECT_EQ(surface.last_presented_ts().count(), ts_before_stop.count());

  // stopped 状态下 seek(0) 或任意目标，应立即刷新目标帧到画面。
  const std::size_t before_seek_zero = surface.presented();
  ASSERT_TRUE(player.seek(std::chrono::nanoseconds::zero()).ok());
  EXPECT_TRUE(player.snapshot().state == TransportState::stopped);
  EXPECT_EQ(player.snapshot().playhead.count(), static_cast<std::int64_t>(0));
  EXPECT_TRUE(surface.presented() > before_seek_zero);
  EXPECT_EQ(surface.last_presented_ts().count(), static_cast<std::int64_t>(0));

  const std::size_t before_seek = surface.presented();
  ASSERT_TRUE(player.seek(std::chrono::milliseconds(400)).ok());
  EXPECT_TRUE(player.snapshot().state == TransportState::stopped);
  EXPECT_EQ(player.snapshot().playhead.count(), static_cast<std::int64_t>(400'000'000));
  EXPECT_TRUE(surface.presented() > before_seek);
  EXPECT_EQ(surface.last_presented_ts().count(), static_cast<std::int64_t>(400'000'000));

  // 再次 stop 后重新 play，仍能从头正常推进。
  ASSERT_TRUE(player.stop().ok());
  ASSERT_TRUE(player.play().ok());
  ASSERT_TRUE(wait_until(player, &playing_advanced));
  ASSERT_TRUE(editor.detach_surface().ok());
}

TEST(EditorPlayer, ProgressCallbackReachesExactOneOnNaturalCompletion) {
  const std::optional<std::filesystem::path> media = resolve_repo_media();
  ASSERT_TRUE(media.has_value());
  const std::u8string root_utf8 = media->parent_path().u8string();
  const std::u8string file_utf8 = media->filename().u8string();

  FakeSurface surface;
  Fixture fixture{std::string(root_utf8.begin(), root_utf8.end())};
  auto created = fixture.make();
  ASSERT_TRUE(created.has_value());
  MediaFlowEditor& editor = *created.value();
  // 250ms 短草稿：快速自然播放到片尾，验证 RationalFps(30000/1001) 与终态 progress == 1.0。
  ASSERT_TRUE(editor.load(media_draft(std::string(file_utf8.begin(), file_utf8.end()), 250)).ok());

  mediaflow::editor::PlayerConfig player_cfg;
  player_cfg.fps = mediaflow::core::RationalFps{30000, 1001};
  player_cfg.fill_mode = mediaflow::editor::FillMode::aspect_fill;
  ASSERT_TRUE(editor.attach_surface(surface, nullptr, player_cfg).ok());

  std::mutex cb_mutex;
  std::condition_variable cb_cv;
  std::vector<mediaflow::editor::PlayerProgress> events;
  bool reached_end = false;

  MediaFlowPlayer& player = editor.player();
  player.set_progress_callback([&](const mediaflow::editor::PlayerProgress& p) {
    {
      std::lock_guard<std::mutex> lock(cb_mutex);
      events.push_back(p);
      if (p.progress >= 1.0 && p.state == TransportState::paused) {
        reached_end = true;
      }
    }
    cb_cv.notify_all();
  });

  ASSERT_TRUE(player.play().ok());
  {
    std::unique_lock<std::mutex> lock(cb_mutex);
    ASSERT_TRUE(cb_cv.wait_for(lock, std::chrono::seconds(5), [&] { return reached_end; }));
  }

  ASSERT_FALSE(events.empty());
  const mediaflow::editor::PlayerProgress& last = events.back();
  EXPECT_EQ(last.duration.count(), static_cast<std::int64_t>(250'000'000));
  EXPECT_EQ(last.playhead.count(), static_cast<std::int64_t>(250'000'000));
  EXPECT_EQ(last.progress, 1.0);
  EXPECT_TRUE(last.state == TransportState::paused);
  ASSERT_TRUE(editor.detach_surface().ok());
}

TEST(EditorVideoPipeline, ReplaceSinkPreservesWarmTrackChains) {
  const std::optional<std::filesystem::path> media = resolve_repo_media();
  ASSERT_TRUE(media.has_value());

  mediaflow::editor::EditorRuntime runtime{mediaflow::core::RationalFps{30, 1}};
  CpuTestRenderer renderer;
  FakeSurface preview_surface;

  struct CountingCommitter final : public mediaflow::core::IFrameCommitter {
    Status commit(const mediaflow::core::VideoToken&, const mediaflow::core::FrameRef&) override {
      ++committed;
      return {};
    }
    std::size_t committed = 0;
  } committer;

  mediaflow::editor::VideoPipeline flow(runtime, renderer, &preview_surface);
  mediaflow::editor::PlayerContent content;
  content.canvas_width = 320;
  content.canvas_height = 180;
  content.duration = std::chrono::milliseconds(500);
  content.sources.emplace(1, mediaflow::editor::SourceEntry{media->string()});
  mediaflow::core::Clip clip;
  clip.id = 1;
  clip.track = 10;
  clip.source = 1;
  clip.timeline_start = std::chrono::nanoseconds::zero();
  clip.source_in = std::chrono::nanoseconds::zero();
  clip.source_out = std::chrono::milliseconds(500);
  ASSERT_TRUE(content.timeline.add_clip(clip).ok());
  content.track_kinds.emplace(10, mediaflow::editor::TrackKind::video);

  ASSERT_TRUE(flow.compile(content).ok());
  ASSERT_EQ(flow.track_count(), std::size_t{1});
  ASSERT_TRUE(flow.sink() != nullptr);
  ASSERT_TRUE(flow.export_sink() == nullptr);

  // 原位热切换到 ExportSink：保留既有轨道链（track_count 不变），可执行导出帧提交。
  ASSERT_TRUE(flow.attach_export_sink(committer).ok());
  EXPECT_EQ(flow.track_count(), std::size_t{1});
  EXPECT_TRUE(flow.sink() == nullptr);
  ASSERT_TRUE(flow.export_sink() != nullptr);

  mediaflow::core::VideoToken token;
  token.context.id = 0;
  token.context.epoch = 1;
  token.context.output_kind = mediaflow::core::OutputKind::export_;
  token.timeline_ts = std::chrono::nanoseconds::zero();
  const auto res = mediaflow::core::sync_wait(flow.execute(token));
  EXPECT_TRUE(res.status == mediaflow::core::ExecStatus::ok);
  EXPECT_EQ(committer.committed, std::size_t{1});

  // 再热切回 PreviewSink：轨道链依然原位保留。
  ASSERT_TRUE(flow.attach_preview_sink(preview_surface).ok());
  EXPECT_EQ(flow.track_count(), std::size_t{1});
  EXPECT_TRUE(flow.sink() != nullptr);
  EXPECT_TRUE(flow.export_sink() == nullptr);
}

TEST(EditorPlayer, ScrubBeforeActivateReturnsNotReady) {
  Fixture fixture{"."};
  auto created = fixture.make();
  ASSERT_TRUE(created.has_value());
  MediaFlowPlayer& player = created.value()->player();

  EXPECT_EQ(player.begin_scrub().error(), ErrorCode::not_ready);
  EXPECT_EQ(player.scrub_to(std::chrono::milliseconds(100)).error(), ErrorCode::not_ready);
  EXPECT_EQ(player.end_scrub().error(), ErrorCode::not_ready);
}

TEST(EditorPlayer, ScrubSessionCoalescesAndEndsPausedWithoutAutoResume) {
  const std::optional<std::filesystem::path> media = resolve_repo_media();
  ASSERT_TRUE(media.has_value());
  const std::u8string root_utf8 = media->parent_path().u8string();
  const std::u8string file_utf8 = media->filename().u8string();

  FakeSurface surface;
  Fixture fixture{std::string(root_utf8.begin(), root_utf8.end())};
  auto created = fixture.make();
  ASSERT_TRUE(created.has_value());
  MediaFlowEditor& editor = *created.value();
  ASSERT_TRUE(editor.load(media_draft(std::string(file_utf8.begin(), file_utf8.end()), 800)).ok());
  ASSERT_TRUE(editor.attach_surface(surface).ok());

  MediaFlowPlayer& player = editor.player();
  ASSERT_TRUE(player.play().ok());
  ASSERT_TRUE(wait_until(player, &playing_advanced));

  // begin_scrub() 停播并进入 Scrub 会话，重复调用幂等。
  ASSERT_TRUE(player.begin_scrub().ok());
  ASSERT_TRUE(player.begin_scrub().ok());
  EXPECT_TRUE(player.snapshot().state == TransportState::paused);

  // 高频非阻塞 scrub_to()：混合 auto_velocity 与 keyframe 策略。
  for (int i = 1; i <= 15; ++i) {
    mediaflow::editor::ScrubOptions opts;
    opts.accuracy = (i % 3 == 0) ? mediaflow::editor::ScrubAccuracy::keyframe
                                 : mediaflow::editor::ScrubAccuracy::auto_velocity;
    ASSERT_TRUE(player.scrub_to(std::chrono::milliseconds(i * 40), opts).ok());
  }

  // end_scrub(final_pos) 精确定帧并严格保持暂停态（引擎绝不自动恢复播放）。
  const std::size_t before_end = surface.presented();
  ASSERT_TRUE(player.end_scrub(std::chrono::milliseconds(320)).ok());
  EXPECT_TRUE(player.snapshot().state == TransportState::paused);
  EXPECT_EQ(player.snapshot().playhead.count(), static_cast<std::int64_t>(320'000'000));
  EXPECT_TRUE(surface.presented() > before_end);
  EXPECT_EQ(surface.last_presented_ts().count(), static_cast<std::int64_t>(320'000'000));

  // 重复 end_scrub() 幂等，之后上层可按业务策略自行决定恢复 play()。
  ASSERT_TRUE(player.end_scrub().ok());
  EXPECT_TRUE(player.snapshot().state == TransportState::paused);
  ASSERT_TRUE(player.play().ok());
  ASSERT_TRUE(wait_until(player, [](const mediaflow::core::TransportSnapshot& s) {
    return s.state == TransportState::playing && s.playhead > std::chrono::milliseconds(340);
  }));
  ASSERT_TRUE(editor.detach_surface().ok());
}

TEST(EditorPlayer, SlowScrubUnderHighDecodeLatencyDoesNotOscillateToKeyframe) {
  const std::optional<std::filesystem::path> media = resolve_repo_media();
  ASSERT_TRUE(media.has_value());
  const std::u8string root_utf8 = media->parent_path().u8string();
  const std::u8string file_utf8 = media->filename().u8string();

  class SlowScrubSurface final : public VideoSurface {
   public:
    Status present(const mediaflow::core::VideoToken& token,
                   const mediaflow::core::FrameRef&) override {
      if (token.scrub.active) {
        std::this_thread::sleep_for(std::chrono::milliseconds(60));
        if (token.scrub.accuracy == mediaflow::core::SeekAccuracy::keyframe) {
          keyframe_steps_.fetch_add(1, std::memory_order_acq_rel);
        } else {
          exact_steps_.fetch_add(1, std::memory_order_acq_rel);
        }
      }
      return {};
    }
    SurfaceInfo info() const override { return SurfaceInfo{640, 360}; }
    mediaflow::hal::IRenderer& renderer() noexcept override { return renderer_; }
    void on_pipeline_destroy() noexcept override {}

    std::size_t keyframe_steps() const noexcept {
      return keyframe_steps_.load(std::memory_order_acquire);
    }
    std::size_t exact_steps() const noexcept {
      return exact_steps_.load(std::memory_order_acquire);
    }

   private:
    CpuTestRenderer renderer_;
    std::atomic<std::size_t> keyframe_steps_{0};
    std::atomic<std::size_t> exact_steps_{0};
  };

  SlowScrubSurface surface;
  Fixture fixture{std::string(root_utf8.begin(), root_utf8.end())};
  auto created = fixture.make();
  ASSERT_TRUE(created.has_value());
  MediaFlowEditor& editor = *created.value();
  ASSERT_TRUE(editor.load(media_draft(std::string(file_utf8.begin(), file_utf8.end()), 1000)).ok());
  ASSERT_TRUE(editor.attach_surface(surface).ok());

  MediaFlowPlayer& player = editor.player();
  ASSERT_TRUE(player.begin_scrub().ok());

  // 模拟 1.5x 匀速慢拖（每 20ms 推进 30ms 时间线），单步呈现/解码耗时 60ms 触发合并；
  // 真实速度仅 1.5x，绝不应因 decode 耗时被吞掉而误判快甩切入 keyframe 模式反复跳回关键帧。
  for (int i = 1; i <= 15; ++i) {
    ASSERT_TRUE(player.scrub_to(std::chrono::milliseconds(i * 30)).ok());
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
  }
  ASSERT_TRUE(player.end_scrub(std::chrono::milliseconds(450)).ok());

  EXPECT_TRUE(surface.exact_steps() >= std::size_t{2});
  EXPECT_EQ(surface.keyframe_steps(), std::size_t{0});
  ASSERT_TRUE(editor.detach_surface().ok());
}

TEST(EditorPlayer, Draft12BackwardScrub4To6sIsMonotonic) {
  const std::filesystem::path draft_path =
      std::filesystem::path(MEDIAFLOW_SOURCE_DIR) / "tests" / "data" / "drafts" /
      "12-preview-image-overlay-720p.json";
  if (!std::filesystem::exists(draft_path)) {
    return;
  }
  std::ifstream ifs(draft_path);
  ASSERT_TRUE(static_cast<bool>(ifs));
  std::string draft_json((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());

  class RealFileOpener final : public AssetOpener {
   public:
    Expected<SourceId> open(std::string_view, std::string_view path) override {
      if (!std::filesystem::exists(std::filesystem::path(path))) {
        return ErrorCode::container_open_failed;
      }
      return SourceId{++next_};
    }

   private:
    std::uint64_t next_ = 0;
  };

  RealFileOpener opener;
  EditorConfig cfg{draft_path.parent_path().string(), &opener};
  auto created = MediaFlowEditor::create(cfg);
  ASSERT_TRUE(created.has_value());
  MediaFlowEditor& editor = *created.value();
  ASSERT_TRUE(editor.load(draft_json).ok());

  class MonotonicTraceSurface final : public VideoSurface {
   public:
    Status present(const mediaflow::core::VideoToken& token,
                   const mediaflow::core::FrameRef&) override {
      if (token.scrub.active) {
        std::lock_guard<std::mutex> lock(mu_);
        steps_.push_back({token.timeline_ts, token.scrub.accuracy});
      }
      return {};
    }
    SurfaceInfo info() const override { return SurfaceInfo{1280, 720}; }
    mediaflow::hal::IRenderer& renderer() noexcept override { return renderer_; }
    void on_pipeline_destroy() noexcept override {}

    std::vector<std::pair<std::chrono::nanoseconds, mediaflow::core::SeekAccuracy>> steps() const {
      std::lock_guard<std::mutex> lock(mu_);
      return steps_;
    }

   private:
    CpuTestRenderer renderer_;
    mutable std::mutex mu_;
    std::vector<std::pair<std::chrono::nanoseconds, mediaflow::core::SeekAccuracy>> steps_;
  };

  MonotonicTraceSurface surface;
  ASSERT_TRUE(editor.attach_surface(surface).ok());
  MediaFlowPlayer& player = editor.player();
  ASSERT_TRUE(player.begin_scrub().ok());

  // 从 6.0s 反向慢拖到 3.5s（覆盖 4~6s 区间）：首拍也不应闪跳到 4.167s 关键帧，全程严格单调递减。
  for (int ms = 5950; ms >= 3500; ms -= 50) {
    ASSERT_TRUE(player.scrub_to(std::chrono::milliseconds(ms)).ok());
    std::this_thread::sleep_for(std::chrono::milliseconds(25));
  }
  ASSERT_TRUE(player.end_scrub(std::chrono::milliseconds(3500)).ok());

  const auto steps = surface.steps();
  ASSERT_TRUE(steps.size() >= std::size_t{5});
  for (std::size_t i = 0; i < steps.size(); ++i) {
    EXPECT_TRUE(steps[i].second == mediaflow::core::SeekAccuracy::exact);
    if (i > 0) {
      EXPECT_TRUE(steps[i].first <= steps[i - 1].first);
    }
  }
  ASSERT_TRUE(editor.detach_surface().ok());
}

TEST(EditorPlayer, Draft13RenderPlanMultiSourceCutAndOverlapTransitionPresentCleanly) {
  const std::filesystem::path draft_path =
      std::filesystem::path(MEDIAFLOW_SOURCE_DIR) /
      "tests/data/drafts/13-preview-renderplan-overlap-720p.json";
  if (!std::filesystem::exists(draft_path)) {
    return;
  }
  std::ifstream ifs(draft_path);
  ASSERT_TRUE(static_cast<bool>(ifs));
  std::string draft_json((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());

  class RealFileOpener final : public AssetOpener {
   public:
    Expected<SourceId> open(std::string_view, std::string_view path) override {
      if (!std::filesystem::exists(std::filesystem::path(path))) {
        return ErrorCode::container_open_failed;
      }
      return SourceId{++next_};
    }

   private:
    std::uint64_t next_ = 0;
  };

  RealFileOpener opener;
  EditorConfig cfg{draft_path.parent_path().string(), &opener};
  auto created = MediaFlowEditor::create(cfg);
  ASSERT_TRUE(created.has_value());
  MediaFlowEditor& editor = *created.value();
  ASSERT_TRUE(editor.load(draft_json).ok());
  EXPECT_TRUE(editor.warnings().empty());

  FakeSurface surface;
  ASSERT_TRUE(editor.attach_surface(surface).ok());
  MediaFlowPlayer& player = editor.player();

  // 1. Clip 1 (BigBuckBunny [0, 3s))
  ASSERT_TRUE(player.seek(std::chrono::milliseconds(500)).ok());
  const std::uint64_t p1 = surface.presented();
  EXPECT_TRUE(p1 > 0);

  // 2. 同源硬切 Clip 2 (BigBuckBunny [3s, 6s))
  ASSERT_TRUE(player.seek(std::chrono::milliseconds(3500)).ok());
  const std::uint64_t p2 = surface.presented();
  EXPECT_TRUE(p2 > p1);

  // 3. 异源硬切 Clip 3 (Sintel [6s, 10s))
  ASSERT_TRUE(player.seek(std::chrono::milliseconds(7000)).ok());
  const std::uint64_t p3 = surface.presented();
  EXPECT_TRUE(p3 > p2);

  // 4. 异源交叠转场 [9s, 10s) (Sintel + BigBuckBunny 双路并发叠化)
  ASSERT_TRUE(player.seek(std::chrono::milliseconds(9500)).ok());
  const std::uint64_t p4 = surface.presented();
  EXPECT_TRUE(p4 > p3);

  ASSERT_TRUE(editor.release_resources().ok());
}

TEST(EditorPlayer, AutoPrewarmsOnActivateAndSupportsExplicitPrepare) {
  const std::optional<std::filesystem::path> media = resolve_repo_media();
  ASSERT_TRUE(media.has_value());
  const std::u8string root_utf8 = media->parent_path().u8string();
  const std::u8string file_utf8 = media->filename().u8string();

  Fixture fixture{std::string(root_utf8.begin(), root_utf8.end())};
  auto created = fixture.make();
  ASSERT_TRUE(created.has_value());
  MediaFlowEditor& editor = *created.value();
  ASSERT_TRUE(editor.load(media_draft(std::string(file_utf8.begin(), file_utf8.end()), 1500)).ok());

  // 未激活播放器时 prepare() 返回 not_ready。
  EXPECT_EQ(editor.player().prepare().error(), ErrorCode::not_ready);

  // attach_surface() 激活播放器后自动向后台 mf-prewarm 线程投递非阻塞首拍预热（不阻塞主线程）。
  FakeSurface surface;
  ASSERT_TRUE(editor.attach_surface(surface).ok());
  MediaFlowPlayer& player = editor.player();

  // 显式非阻塞 prepare() 与强同步 wait_ready=true 均可安全调用。
  ASSERT_TRUE(player.prepare().ok());
  ASSERT_TRUE(player.prepare(mediaflow::editor::PrepareOptions{
                                 std::chrono::milliseconds(200), /*wait_ready=*/true})
                  .ok());

  ASSERT_TRUE(player.play().ok());
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
  while (surface.presented() == 0 && std::chrono::steady_clock::now() < deadline) {
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  EXPECT_TRUE(surface.presented() > 0);
  ASSERT_TRUE(editor.detach_surface().ok());
}
