// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "mediaflow/core/coroutine/sync_wait.hpp"
#include "mediaflow/core/executor/inline_executor.hpp"
#include "mediaflow/core/runtime/audio_flow.hpp"
#include "mediaflow/core/runtime/audio_media_clock.hpp"
#include "mediaflow/core/runtime/audio_mix_stage.hpp"
#include "mediaflow/core/runtime/audio_request.hpp"
#include "mediaflow/core/runtime/audio_sink_stage.hpp"
#include "mediaflow/core/runtime/playback_clock.hpp"
#include "mediaflow/core/runtime/spsc_audio_ring.hpp"
#include "mediaflow/draft/draft_asset.hpp"
#include "mediaflow/editor/audio_flow.hpp"
#include "mediaflow/editor/editor.hpp"
#include "mediaflow/editor/editor_runtime.hpp"
#include "mediaflow/editor/player.hpp"
#include "mediaflow/editor/surface.hpp"
#include "mediaflow/hal/mock/mock_audio_output.hpp"
#include "mediaflow/hal/mock/mock_renderer.hpp"
#include "support/coroutine_test_support.hpp"
#include "support/test_framework.hpp"

namespace {

using mediaflow::core::AudioBlock;
using mediaflow::core::AudioFlowBuilder;
using mediaflow::core::AudioFormat;
using mediaflow::core::AudioMediaClock;
using mediaflow::core::AudioMixStage;
using mediaflow::core::AudioRequest;
using mediaflow::core::AudioResult;
using mediaflow::core::AudioStage;
using mediaflow::core::ErrorCode;
using mediaflow::core::Expected;
using mediaflow::core::FlowError;
using mediaflow::core::IAudioCommitter;
using mediaflow::core::InlineExecutor;
using mediaflow::core::MediaClockSnapshot;
using mediaflow::core::OfflineAudioSinkStage;
using mediaflow::core::PlaybackClock;
using mediaflow::core::PlaybackClockConfig;
using mediaflow::core::PlaybackClockMode;
using mediaflow::core::RealtimeAudioSinkStage;
using mediaflow::core::SampleRange;
using mediaflow::core::SourceId;
using mediaflow::core::SpscAudioRingBuffer;
using mediaflow::core::StageStatus;
using mediaflow::core::Status;
using mediaflow::core::Task;
using mediaflow::core::TrackId;
using mediaflow::editor::AudioFlow;
using mediaflow::editor::EditorConfig;
using mediaflow::editor::EditorRuntime;
using mediaflow::editor::MediaFlowEditor;
using mediaflow::editor::MediaFlowPlayer;
using mediaflow::editor::PlayerContent;
using mediaflow::editor::SurfaceInfo;
using mediaflow::editor::TrackKind;
using mediaflow::editor::VideoSurface;
using mediaflow::hal::MockAudioOutput;
using mediaflow::test::wait_on;

class ConstantAudioStage final : public AudioStage {
 public:
  ConstantAudioStage(std::string_view name, mediaflow::core::Executor& executor, float left,
                     float right)
      : AudioStage(name, executor), left_(left), right_(right) {}

 protected:
  Task<AudioResult> on_execute(const AudioRequest& request) override {
    AudioBlock block = AudioBlock::silence(request.output_format, request.range.frames);
    for (std::int64_t i = 0; i < block.frames; ++i) {
      if (block.format.channel_count >= 1) block.channel_data(0)[i] = left_;
      if (block.format.channel_count >= 2) block.channel_data(1)[i] = right_;
    }
    co_return AudioResult::success(std::move(block), request.range);
  }

 private:
  float left_ = 0.0F;
  float right_ = 0.0F;
};

class RecordingAudioCommitter final : public IAudioCommitter {
 public:
  Status commit(const AudioRequest&, std::span<const float> interleaved_pcm,
                std::size_t frames) override {
    samples.insert(samples.end(), interleaved_pcm.begin(), interleaved_pcm.end());
    total_frames += frames;
    return {};
  }

  std::vector<float> samples;
  std::size_t total_frames = 0;
};

class SimpleOpener final : public mediaflow::draft::AssetOpener {
 public:
  Expected<SourceId> open(std::string_view, std::string_view) override { return SourceId{++next_}; }

 private:
  SourceId next_ = 0;
};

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
    mediaflow::hal::ImportedTexture imported;
    imported.frame = external.owner;
    return imported;
  }

 private:
  mediaflow::hal::IGpuContext& inner_;
};

class CpuTestRenderer final : public mediaflow::hal::IRenderer {
 public:
  mediaflow::hal::RendererCapabilities query_capabilities() const noexcept override {
    return mock_.query_capabilities();
  }
  Status configure(const mediaflow::hal::RendererConfig& config) override {
    config_ = config;
    return mock_.configure(config);
  }
  Task<Expected<mediaflow::hal::RenderResult>> render(
      const mediaflow::hal::RenderRequest&, const mediaflow::core::VideoToken& token) override {
    if (token.cancelled()) co_return ErrorCode::cancelled;
    auto handle = context_.texture_pool(config_.output).acquire();
    mediaflow::hal::RenderResult result;
    result.frame = mediaflow::core::FrameRef(std::move(handle));
    co_return result;
  }
  std::chrono::nanoseconds latency() const noexcept override { return std::chrono::milliseconds(1); }
  mediaflow::hal::IGpuContext& context() noexcept override { return context_; }

 private:
  mediaflow::hal::MockRenderer mock_;
  CpuTestContext context_{mock_.context()};
  mediaflow::hal::RendererConfig config_;
};

class DummySurface final : public VideoSurface {
 public:
  SurfaceInfo info() const override { return SurfaceInfo{320, 240}; }
  mediaflow::hal::IRenderer& renderer() noexcept override { return renderer_; }
  Status present(const mediaflow::core::VideoToken&, const mediaflow::core::FrameRef&) override {
    ++presented_;
    return {};
  }
  void on_flow_destroy() noexcept override {}

  std::size_t presented() const noexcept { return presented_; }

 private:
  CpuTestRenderer renderer_;
  std::size_t presented_ = 0;
};

const char* media_path() {
  const char* path = std::getenv("MEDIAFLOW_TEST_MEDIA");
  return (path != nullptr && path[0] != '\0') ? path : nullptr;
}

std::size_t count_nonzero(std::span<const float> data) {
  std::size_t n = 0;
  for (float v : data) {
    if (std::fabs(v) > 1e-6F) ++n;
  }
  return n;
}

}  // namespace

TEST(AudioCore, SpscRingWritesReadsUnderrunsAndEpochRejects) {
  SpscAudioRingBuffer ring(8, 2);  // 8 stereo frames
  ring.reset(1);

  const std::vector<float> in = {1.0F, -1.0F, 2.0F, -2.0F, 3.0F, -3.0F, 4.0F, -4.0F};
  // 错误代次被拒绝。
  EXPECT_EQ(ring.write(in, 0), std::size_t{0});
  EXPECT_EQ(ring.readable_frames(), std::size_t{0});

  // 正常写入 4 帧。
  EXPECT_EQ(ring.write(in, 1), std::size_t{4});
  EXPECT_EQ(ring.readable_frames(), std::size_t{4});
  EXPECT_EQ(ring.writable_frames(), std::size_t{4});

  // 读 6 帧：前 4 帧有效，后 2 帧欠载填静音并记 1 次 underrun。
  std::vector<float> out(12, 99.0F);
  EXPECT_EQ(ring.read_or_silence(out), std::size_t{4});
  EXPECT_EQ(ring.played_frames(), std::uint64_t{4});
  EXPECT_EQ(ring.underruns(), std::uint64_t{1});
  EXPECT_NEAR(out[0], 1.0F, 1e-6F);
  EXPECT_NEAR(out[7], -4.0F, 1e-6F);
  EXPECT_NEAR(out[8], 0.0F, 1e-6F);
  EXPECT_NEAR(out[11], 0.0F, 1e-6F);

  // 跨边界环绕写入 6 帧再读出验证连续性。
  std::vector<float> wrap_in(12, 0.5F);
  EXPECT_EQ(ring.write(wrap_in, 1), std::size_t{6});
  std::vector<float> wrap_out(12, 0.0F);
  EXPECT_EQ(ring.read_or_silence(wrap_out), std::size_t{6});
  EXPECT_NEAR(wrap_out[0], 0.5F, 1e-6F);
  EXPECT_NEAR(wrap_out[11], 0.5F, 1e-6F);
}

TEST(AudioCore, AudioMediaClockAdvancesBySamplesAndSubtractsLatency) {
  auto fake_now = std::chrono::steady_clock::time_point{std::chrono::seconds(5)};
  AudioMediaClock clock(48000, [&fake_now] { return fake_now; });
  clock.reset_anchor(std::chrono::milliseconds(100), 1.0, 2, true, 48000);

  // 硬件消费 24000 帧（500ms @ 48kHz），设备输出延迟 150ms（例如蓝牙耳机）。
  clock.on_frames_consumed(24000, std::chrono::milliseconds(150));
  const MediaClockSnapshot snap1 = clock.snapshot();
  EXPECT_TRUE(snap1.running);
  EXPECT_EQ(snap1.epoch, std::uint64_t{2});
  // 100ms + (500ms - 150ms) = 450ms。
  EXPECT_EQ(snap1.playhead, std::chrono::milliseconds(450));

  // 回调间隙短时墙钟插值（+10ms -> 460ms），超过 50ms 上限被钳制在 +50ms（500ms）。
  fake_now += std::chrono::milliseconds(10);
  EXPECT_EQ(clock.snapshot().playhead, std::chrono::milliseconds(460));
  fake_now += std::chrono::milliseconds(200);
  EXPECT_EQ(clock.snapshot().playhead, std::chrono::milliseconds(500));
}

TEST(AudioCore, AudioMixAndSinksShareUpstreamForRealtimeAndOffline) {
  InlineExecutor executor;
  SpscAudioRingBuffer ring(64, 2);
  ring.reset(1);

  AudioFlowBuilder rt_builder;
  auto& t1 = rt_builder.add_stage<ConstantAudioStage>("t1", executor, 0.6F, -0.4F);
  auto& t2 = rt_builder.add_stage<ConstantAudioStage>("t2", executor, 0.7F, -0.3F);
  auto& mix = rt_builder.add_stage<AudioMixStage>("mix", executor, std::vector<TrackId>{1, 2});
  auto& rt_sink = rt_builder.add_stage<RealtimeAudioSinkStage>("rt", executor, ring);
  ASSERT_EQ(rt_builder.connect(t1, mix), FlowError::none);
  ASSERT_EQ(rt_builder.connect(t2, mix), FlowError::none);
  ASSERT_EQ(rt_builder.connect(mix, rt_sink), FlowError::none);
  ASSERT_EQ(rt_builder.set_output(rt_sink), FlowError::none);
  auto rt_built = rt_builder.build();
  ASSERT_TRUE(rt_built.ok());

  AudioRequest req;
  req.context.epoch = 1;
  req.range = SampleRange{0, 4};
  req.output_format = AudioFormat{48000, 2};
  EXPECT_EQ(wait_on(executor, rt_built.flow.execute(req)).status, StageStatus::ok);
  EXPECT_EQ(rt_sink.written_frames(), std::uint64_t{4});

  std::vector<float> rt_out(8, 0.0F);
  EXPECT_EQ(ring.read_or_silence(rt_out), std::size_t{4});
  // 左声道 0.6 + 0.7 = 1.3 -> 限幅 1.0；右声道 -0.4 + -0.3 = -0.7。
  EXPECT_NEAR(rt_out[0], 1.0F, 1e-5F);
  EXPECT_NEAR(rt_out[1], -0.7F, 1e-5F);

  // 主静音时仍产出等长静音块。
  req.master_muted = true;
  EXPECT_EQ(wait_on(executor, rt_built.flow.execute(req)).status, StageStatus::ok);
  std::vector<float> muted_out(8, 1.0F);
  EXPECT_EQ(ring.read_or_silence(muted_out), std::size_t{4});
  EXPECT_EQ(count_nonzero(muted_out), std::size_t{0});

  // 离线导出汇点复用相同混音逻辑。
  RecordingAudioCommitter committer;
  AudioFlowBuilder off_builder;
  auto& ot1 = off_builder.add_stage<ConstantAudioStage>("ot1", executor, 0.25F, 0.5F);
  auto& omix = off_builder.add_stage<AudioMixStage>("omix", executor, std::vector<TrackId>{1});
  auto& osink = off_builder.add_stage<OfflineAudioSinkStage>("off", executor, committer);
  ASSERT_EQ(off_builder.connect(ot1, omix), FlowError::none);
  ASSERT_EQ(off_builder.connect(omix, osink), FlowError::none);
  ASSERT_EQ(off_builder.set_output(osink), FlowError::none);
  auto off_built = off_builder.build();
  ASSERT_TRUE(off_built.ok());

  req.master_muted = false;
  EXPECT_EQ(wait_on(executor, off_built.flow.execute(req)).status, StageStatus::ok);
  EXPECT_EQ(committer.total_frames, std::size_t{4});
  ASSERT_EQ(committer.samples.size(), std::size_t{8});
  EXPECT_NEAR(committer.samples[0], 0.25F, 1e-5F);
  EXPECT_NEAR(committer.samples[1], 0.5F, 1e-5F);
}

TEST(AudioFlow, IndependentReadersDecodeForwardReverseAndCoexistWithVideo) {
  const char* media = media_path();
  if (media == nullptr) {
    std::fprintf(stderr, "    skipped: MEDIAFLOW_TEST_MEDIA not set\n");
    return;
  }

  // 1. 直接验证 AudioFlow 独立音频 Reader 的正放与分段窗口倒放（OfflineAudioSink）。
  EditorRuntime runtime(30);
  PlayerContent content;
  content.sources.emplace(1, mediaflow::editor::SourceEntry{media});
  content.track_kinds.emplace(10, TrackKind::audio);
  content.duration = std::chrono::milliseconds(600);

  mediaflow::core::Clip fwd;
  fwd.id = 1;
  fwd.track = 10;
  fwd.source = 1;
  fwd.timeline_start = std::chrono::milliseconds(0);
  fwd.source_in = std::chrono::milliseconds(0);
  fwd.source_out = std::chrono::milliseconds(300);
  ASSERT_TRUE(content.timeline.add_clip(fwd).ok());

  mediaflow::core::Clip rev;
  rev.id = 2;
  rev.track = 10;
  rev.source = 1;
  rev.timeline_start = std::chrono::milliseconds(300);
  rev.source_in = std::chrono::milliseconds(300);
  rev.source_out = std::chrono::milliseconds(0);
  rev.reversed = true;
  ASSERT_TRUE(content.timeline.add_clip(rev).ok());

  RecordingAudioCommitter committer;
  AudioFlow audio_flow(runtime, committer);
  ASSERT_TRUE(audio_flow.compile(content).ok());
  EXPECT_TRUE(audio_flow.has_tracks());

  // 渲染前半正放（0..300ms）和后半倒放（300..600ms），每次 20ms（960 帧）。
  constexpr std::int64_t kBlock = 960;
  for (std::int64_t start = 0; start < 28800; start += kBlock) {
    AudioRequest req =
        audio_flow.make_request(SampleRange{start, kBlock}, 0, {}, 1.0, 1.0F, false);
    const AudioResult res = mediaflow::core::sync_wait(audio_flow.flow().execute(req));
    ASSERT_TRUE(res.ok());
  }
  EXPECT_EQ(committer.total_frames, std::size_t{28800});
  const std::size_t half = committer.samples.size() / 2;
  EXPECT_TRUE(count_nonzero(std::span<const float>(committer.samples.data(), half)) > 0);
  EXPECT_TRUE(count_nonzero(std::span<const float>(committer.samples.data() + half, half)) > 0);
  audio_flow.shutdown();

  // 2. 端到端集成测试：同一 MP4 同时挂视频轨 + 音频轨，各自独立 Reader 并发播放。
  const std::filesystem::path path(media);
  const std::u8string root_u8 = path.parent_path().u8string();
  const std::u8string file_u8 = path.filename().u8string();
  const std::string root(root_u8.begin(), root_u8.end());
  const std::string file(file_u8.begin(), file_u8.end());

  const std::string draft =
      std::string(R"json({"canvas":{"width":320,"height":240},"assets":[{"id":"a","path":")json") +
      file +
      R"json("}],"tracks":[{"id":"v1","kind":"video","clips":[{"type":"video","asset":"a","timeline":{"start":0,"end":800},"source":{"in":0,"out":800}}]},)json" +
      R"json({"id":"a1","kind":"audio","clips":[{"type":"audio","asset":"a","timeline":{"start":0,"end":800},"source":{"in":0,"out":800}}]}]})json";

  SimpleOpener opener;
  DummySurface surface;
  MockAudioOutput audio_output(std::chrono::milliseconds(10));

  auto created = MediaFlowEditor::create(EditorConfig{root, &opener});
  ASSERT_TRUE(created.has_value());
  MediaFlowEditor& editor = *created.value();
  ASSERT_TRUE(editor.load(draft).ok());
  ASSERT_TRUE(editor.attach_surface(surface, &audio_output).ok());

  MediaFlowPlayer& player = editor.player();
  ASSERT_TRUE(player.play().ok());
  EXPECT_TRUE(audio_output.running());

  // 模拟声卡回调拉取 3 个 20ms quantum：回调必须 100% 填满且产出真实非零音频样本。
  std::size_t nonzero_total = 0;
  for (int i = 0; i < 3; ++i) {
    std::vector<float> quantum(960 * 2, 0.0F);
    EXPECT_EQ(audio_output.pull(quantum), std::size_t{0});
    nonzero_total += count_nonzero(quantum);
  }
  EXPECT_TRUE(nonzero_total > 0);

  // Seek 与暂停/停止协同无卡死、无冲突。
  ASSERT_TRUE(player.seek(std::chrono::milliseconds(300)).ok());
  ASSERT_TRUE(player.pause().ok());
  EXPECT_FALSE(audio_output.running());
  ASSERT_TRUE(player.stop().ok());
  ASSERT_TRUE(editor.detach_surface().ok());
}

TEST(AudioFlow, VideoTrackImplicitlyProducesAudioWithSpeedReverseUnlessVolumeZero) {
  const char* media = media_path();
  if (media == nullptr) {
    std::fprintf(stderr, "    skipped: MEDIAFLOW_TEST_MEDIA not set\n");
    return;
  }

  const std::filesystem::path path(media);
  const std::u8string root_u8 = path.parent_path().u8string();
  const std::u8string file_u8 = path.filename().u8string();
  const std::string root(root_u8.begin(), root_u8.end());
  const std::string file(file_u8.begin(), file_u8.end());

  // 1. 仅声明视频轨（不写任何 audio 轨），带 2 倍速与倒放，默认应自动产生伴随音频。
  const std::string video_only_draft =
      std::string(R"json({"canvas":{"width":320,"height":240},"assets":[{"id":"a","path":")json") +
      file +
      R"json("}],"tracks":[{"id":"v1","kind":"video","clips":[)json" +
      R"json({"type":"video","asset":"a","speed":2.0,"reverse":true,"timeline":{"start":0,"end":600},"source":{"in":0,"out":1200}})json" +
      R"json(]}]})json";

  SimpleOpener opener;
  DummySurface surface;
  MockAudioOutput audio_output(std::chrono::milliseconds(10));

  auto created = MediaFlowEditor::create(EditorConfig{root, &opener});
  ASSERT_TRUE(created.has_value());
  MediaFlowEditor& editor = *created.value();
  ASSERT_TRUE(editor.load(video_only_draft).ok());
  ASSERT_TRUE(editor.attach_surface(surface, &audio_output).ok());

  ASSERT_TRUE(editor.player().play().ok());
  EXPECT_TRUE(audio_output.running());

  std::size_t nonzero_total = 0;
  for (int i = 0; i < 3; ++i) {
    std::vector<float> quantum(960 * 2, 0.0F);
    EXPECT_EQ(audio_output.pull(quantum), std::size_t{0});
    nonzero_total += count_nonzero(quantum);
  }
  EXPECT_TRUE(nonzero_total > 0);
  ASSERT_TRUE(editor.detach_surface().ok());

  // 2. 视频片段显式 volume=0 时，不产生伴随音频（音频设备不启动）。
  const std::string muted_video_draft =
      std::string(R"json({"canvas":{"width":320,"height":240},"assets":[{"id":"a","path":")json") +
      file +
      R"json("}],"tracks":[{"id":"v1","kind":"video","clips":[)json" +
      R"json({"type":"video","asset":"a","volume":0,"timeline":{"start":0,"end":600},"source":{"in":0,"out":600}})json" +
      R"json(]}]})json";

  MockAudioOutput silent_output(std::chrono::milliseconds(10));
  ASSERT_TRUE(editor.load(muted_video_draft).ok());
  ASSERT_TRUE(editor.attach_surface(surface, &silent_output).ok());
  ASSERT_TRUE(editor.player().play().ok());
  EXPECT_FALSE(silent_output.running());
  ASSERT_TRUE(editor.detach_surface().ok());
}

TEST(AudioFlow, Draft09ReverseEditPlaysAudioTrackForwardAndReverse) {
  const std::filesystem::path draft_path =
      std::filesystem::path("tests/data/drafts/09-preview-reverse-edit-720p.json");
  if (!std::filesystem::exists(draft_path)) {
    return;
  }
  std::ifstream in(draft_path, std::ios::binary);
  ASSERT_TRUE(in.good());
  const std::string json((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
  const std::u8string root_u8 = draft_path.parent_path().u8string();
  const std::string root(root_u8.begin(), root_u8.end());

  SimpleOpener opener;
  DummySurface surface;
  MockAudioOutput audio_output(std::chrono::milliseconds(10));

  auto created = MediaFlowEditor::create(EditorConfig{root, &opener});
  ASSERT_TRUE(created.has_value());
  MediaFlowEditor& editor = *created.value();
  ASSERT_TRUE(editor.load(json).ok());
  EXPECT_TRUE(editor.warnings().empty());
  ASSERT_EQ(editor.track_order().size(), std::size_t{4});
  ASSERT_TRUE(editor.attach_surface(surface, &audio_output).ok());

  MediaFlowPlayer& player = editor.player();
  ASSERT_TRUE(player.play().ok());
  EXPECT_TRUE(audio_output.running());

  // 0..60ms 正放段：拉取音频应产出真实非零样本且带淡入，且左右声道波形连续无跨帧爆音跳变。
  std::size_t fwd_nonzero = 0;
  float max_step_delta = 0.0F;
  float prev_l = 0.0F;
  float prev_r = 0.0F;
  bool have_prev = false;
  for (int i = 0; i < 6; ++i) {
    std::vector<float> quantum(960 * 2, 0.0F);
    EXPECT_EQ(audio_output.pull(quantum), std::size_t{0});
    fwd_nonzero += count_nonzero(quantum);
    for (std::size_t f = 0; f < 960; ++f) {
      const float l = quantum[f * 2];
      const float r = quantum[f * 2 + 1];
      if (have_prev) {
        max_step_delta = std::max(max_step_delta, std::fabs(l - prev_l));
        max_step_delta = std::max(max_step_delta, std::fabs(r - prev_r));
      }
      prev_l = l;
      prev_r = r;
      have_prev = true;
    }
  }
  EXPECT_TRUE(fwd_nonzero > 0);
  EXPECT_TRUE(max_step_delta < 0.15F);

  // Seek 到 5500ms（后半倒放段）：音频应继续产出真实非零样本。
  ASSERT_TRUE(player.seek(std::chrono::milliseconds(5500)).ok());
  EXPECT_TRUE(audio_output.running());
  std::size_t rev_nonzero = 0;
  for (int i = 0; i < 3; ++i) {
    std::vector<float> quantum(960 * 2, 0.0F);
    EXPECT_EQ(audio_output.pull(quantum), std::size_t{0});
    rev_nonzero += count_nonzero(quantum);
  }
  EXPECT_TRUE(rev_nonzero > 0);

  ASSERT_TRUE(player.stop().ok());
  ASSERT_TRUE(editor.detach_surface().ok());
}

TEST(AudioFlow, Draft10EmbeddedMp4AudioFollowsVideoSpeedAndReverse) {
  const std::filesystem::path draft_path =
      std::filesystem::path("tests/data/drafts/10-preview-video-embedded-audio-720p.json");
  if (!std::filesystem::exists(draft_path)) {
    return;
  }
  std::ifstream in(draft_path, std::ios::binary);
  ASSERT_TRUE(in.good());
  const std::string json((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
  const std::u8string root_u8 = draft_path.parent_path().u8string();
  const std::string root(root_u8.begin(), root_u8.end());

  SimpleOpener opener;
  DummySurface surface;
  MockAudioOutput audio_output(std::chrono::milliseconds(10));

  auto created = MediaFlowEditor::create(EditorConfig{root, &opener});
  ASSERT_TRUE(created.has_value());
  MediaFlowEditor& editor = *created.value();
  ASSERT_TRUE(editor.load(json).ok());
  EXPECT_TRUE(editor.warnings().empty());
  ASSERT_EQ(editor.track_order().size(), std::size_t{2});  // 无显式 audio 轨
  ASSERT_TRUE(editor.attach_surface(surface, &audio_output).ok());

  MediaFlowPlayer& player = editor.player();
  ASSERT_TRUE(player.play().ok());
  EXPECT_TRUE(audio_output.running());

  auto pull_segment_nonzero = [&]() {
    std::size_t nz = 0;
    for (int i = 0; i < 4; ++i) {
      std::vector<float> quantum(960 * 2, 0.0F);
      EXPECT_EQ(audio_output.pull(quantum), std::size_t{0});
      nz += count_nonzero(quantum);
    }
    return nz;
  };

  // 段 1（0ms）：1.0x 正放
  EXPECT_TRUE(pull_segment_nonzero() > 0);
  // 段 2（4500ms）：1.5x 变速正放
  ASSERT_TRUE(player.seek(std::chrono::milliseconds(4500)).ok());
  EXPECT_TRUE(pull_segment_nonzero() > 0);
  // 段 3（7500ms）：1.0x 倒放
  ASSERT_TRUE(player.seek(std::chrono::milliseconds(7500)).ok());
  EXPECT_TRUE(pull_segment_nonzero() > 0);

  ASSERT_TRUE(player.stop().ok());
  ASSERT_TRUE(editor.detach_surface().ok());
}

TEST(AudioFlow, Draft11ClipCMonoAudioSpeedAndReverse) {
  const std::filesystem::path draft_path =
      std::filesystem::path("tests/data/drafts/11-preview-clip-c-av.json");
  if (!std::filesystem::exists(draft_path)) {
    return;
  }
  std::ifstream in(draft_path, std::ios::binary);
  ASSERT_TRUE(in.good());
  const std::string json((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
  const std::u8string root_u8 = draft_path.parent_path().u8string();
  const std::string root(root_u8.begin(), root_u8.end());

  SimpleOpener opener;
  DummySurface surface;
  MockAudioOutput audio_output(std::chrono::milliseconds(10));

  auto created = MediaFlowEditor::create(EditorConfig{root, &opener});
  ASSERT_TRUE(created.has_value());
  MediaFlowEditor& editor = *created.value();
  ASSERT_TRUE(editor.load(json).ok());
  EXPECT_TRUE(editor.warnings().empty());
  ASSERT_TRUE(editor.attach_surface(surface, &audio_output).ok());

  MediaFlowPlayer& player = editor.player();
  ASSERT_TRUE(player.play().ok());
  EXPECT_TRUE(audio_output.running());

  auto verify_segment = [&](std::chrono::milliseconds seek_ms) {
    if (seek_ms.count() > 0) {
      ASSERT_TRUE(player.seek(seek_ms).ok());
    }
    std::size_t nz = 0;
    float max_delta = 0.0F;
    float prev_l = 0.0F;
    float prev_r = 0.0F;
    bool have_prev = false;
    for (int i = 0; i < 4; ++i) {
      std::vector<float> quantum(960 * 2, 0.0F);
      EXPECT_EQ(audio_output.pull(quantum), std::size_t{0});
      nz += count_nonzero(quantum);
      for (std::size_t f = 0; f < 960; ++f) {
        const float l = quantum[f * 2];
        const float r = quantum[f * 2 + 1];
        if (have_prev) {
          max_delta = std::max(max_delta, std::fabs(l - prev_l));
          max_delta = std::max(max_delta, std::fabs(r - prev_r));
        }
        prev_l = l;
        prev_r = r;
        have_prev = true;
      }
    }
    EXPECT_TRUE(nz > 0);
    EXPECT_TRUE(max_delta < 0.25F);
  };

  verify_segment(std::chrono::milliseconds(0));     // 1.0x 正放
  verify_segment(std::chrono::milliseconds(3500));  // 1.5x 加速正放
  verify_segment(std::chrono::milliseconds(5500));  // 0.75x 慢速倒放
  verify_segment(std::chrono::milliseconds(8500));  // 1.5x 加速倒放

  ASSERT_TRUE(player.stop().ok());
  ASSERT_TRUE(editor.detach_surface().ok());
}

TEST(PlaybackClock, SwitchesFromStartupGraceToAudioMasterWithBluetoothLatency) {
  auto fake_now = std::chrono::steady_clock::time_point{std::chrono::seconds(100)};
  PlaybackClockConfig cfg;
  cfg.sample_rate = 48000;
  cfg.audio_startup_grace = std::chrono::milliseconds(80);
  cfg.audio_stall_threshold = std::chrono::milliseconds(150);

  PlaybackClock clock(cfg, [&]() { return fake_now; });
  clock.reset(std::chrono::seconds(1), 1.0, /*epoch=*/3, /*running=*/true, fake_now,
              /*audio_expected=*/true, 48000);

  // 启动宽限期内尚未收到首拍硬件回调：保持在锚点 1.0s 不提前跳跑。
  EXPECT_EQ(clock.mode(), PlaybackClockMode::audio_starting);
  fake_now += std::chrono::milliseconds(20);
  EXPECT_EQ(clock.snapshot().playhead.count(),
            std::chrono::nanoseconds(std::chrono::seconds(1)).count());

  // 模拟 200ms 高延迟蓝牙耳机：收到首拍 480 帧（10ms）即切换 Audio Master，播头不倒退。
  clock.on_audio_consumed(480, std::chrono::milliseconds(200));
  EXPECT_EQ(clock.mode(), PlaybackClockMode::audio_master);
  EXPECT_EQ(clock.snapshot().playhead.count(),
            std::chrono::nanoseconds(std::chrono::seconds(1)).count());

  // 继续消费 24 拍（累计 25 拍 = 250ms @ 48kHz）：扣除 200ms 蓝牙延迟，播头精确在 1.050s。
  for (int i = 0; i < 24; ++i) {
    fake_now += std::chrono::milliseconds(10);
    clock.on_audio_consumed(480, std::chrono::milliseconds(200));
  }
  const MediaClockSnapshot snap = clock.snapshot();
  EXPECT_EQ(snap.epoch, std::uint64_t{3});
  EXPECT_TRUE(snap.running);
  EXPECT_EQ(snap.playhead.count(),
            std::chrono::nanoseconds(std::chrono::milliseconds(1050)).count());
}

TEST(PlaybackClock, FallsBackToWallWhenNoAudioCallbacksArrive) {
  auto fake_now = std::chrono::steady_clock::time_point{std::chrono::seconds(10)};
  PlaybackClockConfig cfg;
  cfg.audio_startup_grace = std::chrono::milliseconds(80);
  PlaybackClock clock(cfg, [&]() { return fake_now; });

  clock.reset(std::chrono::milliseconds(500), 1.0, 1, true, fake_now, /*audio_expected=*/true,
              48000);
  fake_now += std::chrono::milliseconds(40);
  EXPECT_EQ(clock.mode(), PlaybackClockMode::audio_starting);
  EXPECT_EQ(clock.snapshot().playhead.count(),
            std::chrono::nanoseconds(std::chrono::milliseconds(500)).count());

  // 超过启动宽限期仍无硬件回调（如单测 MockAudioOutput）：自动平滑降级到墙钟，不冻屏。
  fake_now += std::chrono::milliseconds(40);
  EXPECT_EQ(clock.mode(), PlaybackClockMode::audio_fallback);
  EXPECT_EQ(clock.snapshot().playhead.count(),
            std::chrono::nanoseconds(std::chrono::milliseconds(500)).count());

  fake_now += std::chrono::milliseconds(100);
  EXPECT_EQ(clock.snapshot().playhead.count(),
            std::chrono::nanoseconds(std::chrono::milliseconds(600)).count());
}

TEST(PlaybackClock, MidPlaybackStallFallsBackSmoothlyAndSeekReentersAudioMaster) {
  auto fake_now = std::chrono::steady_clock::time_point{std::chrono::seconds(50)};
  PlaybackClockConfig cfg;
  cfg.audio_startup_grace = std::chrono::milliseconds(80);
  cfg.audio_stall_threshold = std::chrono::milliseconds(150);
  PlaybackClock clock(cfg, [&]() { return fake_now; });

  clock.reset(std::chrono::nanoseconds::zero(), 1.0, 1, true, fake_now, /*audio_expected=*/true,
              48000);

  // 正常消费 500ms（延迟 20ms）→ 播头 480ms。
  for (int i = 0; i < 50; ++i) {
    fake_now += std::chrono::milliseconds(10);
    clock.on_audio_consumed(480, std::chrono::milliseconds(20));
  }
  EXPECT_EQ(clock.mode(), PlaybackClockMode::audio_master);
  const std::int64_t before_stall = clock.snapshot().playhead.count();
  EXPECT_EQ(before_stall, std::chrono::nanoseconds(std::chrono::milliseconds(480)).count());

  // 硬件断流 200ms（超过 150ms 停滞阈值）：无缝降级回墙钟，单调不倒退。
  fake_now += std::chrono::milliseconds(200);
  EXPECT_EQ(clock.mode(), PlaybackClockMode::audio_fallback);
  const std::int64_t at_fallback = clock.snapshot().playhead.count();
  EXPECT_TRUE(at_fallback >= before_stall);

  fake_now += std::chrono::milliseconds(100);
  EXPECT_EQ(clock.snapshot().playhead.count(),
            at_fallback + std::chrono::nanoseconds(std::chrono::milliseconds(100)).count());

  // Seek 重锚到 3.0s（代次 2）：清除降级锁存，新回调到来后重新进入 Audio Master。
  clock.reset(std::chrono::seconds(3), 1.0, 2, true, fake_now, /*audio_expected=*/true, 48000);
  EXPECT_EQ(clock.mode(), PlaybackClockMode::audio_starting);
  fake_now += std::chrono::milliseconds(10);
  clock.on_audio_consumed(480, std::chrono::milliseconds(0));
  EXPECT_EQ(clock.mode(), PlaybackClockMode::audio_master);
  EXPECT_EQ(clock.snapshot().playhead.count(),
            std::chrono::nanoseconds(std::chrono::milliseconds(3010)).count());
}

TEST(AudioFlow, PlayerAudioMasterDrainsBluetoothLatencyAtEosAndKeepsClockWhileMuted) {
  std::filesystem::path clip_c;
  for (const auto& candidate :
       {std::filesystem::path("tests/data/media/clip-c.mp4"),
        std::filesystem::path("../tests/data/media/clip-c.mp4"),
        std::filesystem::path("../../tests/data/media/clip-c.mp4")}) {
    if (std::filesystem::exists(candidate)) {
      clip_c = std::filesystem::absolute(candidate);
      break;
    }
  }
  ASSERT_FALSE(clip_c.empty());

  const std::u8string root_u8 = clip_c.parent_path().u8string();
  const std::u8string file_u8 = clip_c.filename().u8string();
  const std::string root(root_u8.begin(), root_u8.end());
  const std::string file(file_u8.begin(), file_u8.end());

  // 400ms 短片段 + 200ms 高延迟模拟蓝牙耳机：验证
  // 1. 静音期间声卡仍按 48kHz 消费静音帧并维持 Audio Master；
  // 2. 音频预渲染到达 400ms 后（audio_eos_），播头仍扣除 200ms 延迟停在 ~200ms 不提前截断；
  // 3. 继续拉走最后 200ms 硬件排空静音后，播头精确抵达 400ms 并正常停在片尾。
  const std::string draft = std::string(R"json({
    "version": 1,
    "canvas": {"width": 320, "height": 180},
    "assets": [{"id": "c", "path": ")json") +
                            file + R"json("}],
    "tracks": [
      {"id": "v1", "kind": "video", "clips": [
        {"type": "video", "asset": "c", "layer": 0,
         "timeline": {"start": 0, "end": 400},
         "source": {"in": 0, "out": 400}}
      ]}
    ]
  })json";

  SimpleOpener opener;
  DummySurface surface;
  MockAudioOutput audio_output(std::chrono::milliseconds(200));

  auto created = MediaFlowEditor::create(EditorConfig{root, &opener});
  ASSERT_TRUE(created.has_value());
  MediaFlowEditor& editor = *created.value();
  ASSERT_TRUE(editor.load(draft).ok());
  ASSERT_TRUE(editor.attach_surface(surface, &audio_output).ok());

  MediaFlowPlayer& player = editor.player();
  ASSERT_TRUE(player.play().ok());
  EXPECT_TRUE(audio_output.running());

  std::vector<float> quantum(960 * 2, 0.0F);
  // 前 200ms（10 块 × 20ms）有声拉流，随后开启静音继续拉 200ms（覆盖完 400ms 素材）。
  std::size_t unmuted_nonzero = 0;
  for (int i = 0; i < 10; ++i) {
    EXPECT_EQ(audio_output.pull(quantum), std::size_t{0});
    unmuted_nonzero += count_nonzero(quantum);
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  EXPECT_TRUE(unmuted_nonzero > 0);

  ASSERT_TRUE(player.set_mute(true).ok());
  for (int i = 0; i < 10; ++i) {
    audio_output.pull(quantum);
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }

  // 此时 400ms 音频样本已全部送进蓝牙硬件缓冲，但蓝牙仍有 200ms 输出延迟：
  // 主时钟播头应在 ~200ms 附近（绝不得提前撞到 400ms 截断），播放器仍保持 playing。
  const auto mid_snap = player.snapshot();
  EXPECT_TRUE(mid_snap.state == mediaflow::core::TransportState::playing);
  EXPECT_TRUE(mid_snap.playhead < std::chrono::milliseconds(350));

  // 继续拉走最后 200ms 硬件排空缓冲：audio_eos_ 推进时钟穿过 400ms，自然结束并暂停在 400ms。
  for (int i = 0; i < 15; ++i) {
    if (player.snapshot().state == mediaflow::core::TransportState::paused) {
      break;
    }
    audio_output.pull(quantum);
    std::this_thread::sleep_for(std::chrono::milliseconds(15));
  }
  const auto end_snap = player.snapshot();
  EXPECT_TRUE(end_snap.state == mediaflow::core::TransportState::paused);
  EXPECT_EQ(end_snap.playhead.count(),
            std::chrono::nanoseconds(std::chrono::milliseconds(400)).count());

  ASSERT_TRUE(editor.detach_surface().ok());
}
