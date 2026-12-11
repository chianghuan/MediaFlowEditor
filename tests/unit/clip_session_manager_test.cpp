// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#include <chrono>
#include <cstdint>
#include <memory>
#include <vector>

#include "mediaflow/core/runtime/render_plan.hpp"
#include "mediaflow/pipeline/clip_session_manager.hpp"
#include "support/test_framework.hpp"

namespace {

using mediaflow::core::Clip;
using mediaflow::core::ClipId;
using mediaflow::core::SequenceSpec;
using mediaflow::core::SourceId;
using mediaflow::core::Status;
using mediaflow::core::Timeline;
using mediaflow::core::TrackId;
using mediaflow::pipeline::ClipPrewarmTarget;
using mediaflow::pipeline::ClipSessionManager;
using mediaflow::pipeline::ClipSessionManagerConfig;
using mediaflow::pipeline::ClipSessionState;
using mediaflow::pipeline::IClipDecodeSession;

std::chrono::nanoseconds ms(std::int64_t v) { return std::chrono::milliseconds(v); }

struct FakeCounters {
  ClipId created_clip = 0;
  SourceId source = 0;
  int open_calls = 0;
  int configure_calls = 0;
  int handoff_calls = 0;
  int close_calls = 0;
};

class FakeClipSession final : public IClipDecodeSession {
 public:
  explicit FakeClipSession(FakeCounters& c) : c_(c) {}
  Status open_container() override {
    ++c_.open_calls;
    return {};
  }
  Status configure_decoder() override {
    ++c_.configure_calls;
    return {};
  }
  void on_handoff_to_clip(ClipId) noexcept override { ++c_.handoff_calls; }
  void close() noexcept override { ++c_.close_calls; }

 private:
  FakeCounters& c_;
};

struct SessionRecorder {
  std::vector<std::unique_ptr<FakeCounters>> log;

  ClipSessionManager::SessionFactory factory() {
    return [this](ClipId clip_id, SourceId source_id) -> std::unique_ptr<IClipDecodeSession> {
      auto c = std::make_unique<FakeCounters>();
      c->created_clip = clip_id;
      c->source = source_id;
      FakeCounters& ref = *c;
      log.push_back(std::move(c));
      return std::make_unique<FakeClipSession>(ref);
    };
  }
};

}  // namespace

TEST(ClipSessionManager, SameSourceOverlapGetsTwoIndependentSessionsNoThrashing) {
  SessionRecorder rec;
  ClipSessionManagerConfig cfg;
  cfg.soft_max_decoders = 1;  // 故意压成 1 路验证交叠转场必发超发
  ClipSessionManager mgr(cfg, rec.factory());

  const auto now = ClipSessionManager::WallClock::now();
  // Clip 1 和 Clip 2 指向同一个 SourceId(77) 但同时活跃（同源交叠转场）：
  // 必须各自拿到独立解码会话，绝不复刻 Olive 的同源共享 seek thrashing 缺陷！
  auto g1 = mgr.acquire_active(ClipId{1}, SourceId{77}, now);
  auto g2 = mgr.acquire_active(ClipId{2}, SourceId{77}, now);
  ASSERT_TRUE(g1.has_value() && g2.has_value());
  EXPECT_NE(g1.value().get(), g2.value().get());
  EXPECT_EQ(rec.log.size(), std::size_t{2});
  EXPECT_EQ(mgr.stats().active_decoders, std::size_t{2});
  EXPECT_EQ(mgr.stats().same_source_handoffs, std::uint64_t{0});

  g1.value().release();
  EXPECT_EQ(mgr.state_of(ClipId{1}), ClipSessionState::cooldown);
  EXPECT_EQ(mgr.state_of(ClipId{2}), ClipSessionState::active);

  g2.value().release();
  EXPECT_EQ(mgr.state_of(ClipId{2}), ClipSessionState::cooldown);
  EXPECT_EQ(mgr.stats().active_decoders, std::size_t{0});
  EXPECT_EQ(mgr.stats().cooldown_decoders, std::size_t{2});
}

TEST(ClipSessionManager, SameSourceHardCutHandsOffCooldownSessionWithZeroReopen) {
  SessionRecorder rec;
  ClipSessionManagerConfig cfg;
  cfg.soft_max_decoders = 4;
  ClipSessionManager mgr(cfg, rec.factory());

  const auto t0 = ClipSessionManager::WallClock::now();
  IClipDecodeSession* raw_first = nullptr;
  {
    auto g1 = mgr.acquire_active(ClipId{1}, SourceId{55}, t0);
    ASSERT_TRUE(g1.has_value());
    raw_first = g1.value().get();
  }
  // Clip 1 播完离开进入 cooldown。
  EXPECT_EQ(mgr.state_of(ClipId{1}), ClipSessionState::cooldown);

  // 同源硬切到 Clip 2（同 SourceId 55）：应直接把 Clip 1 的热会话原地过户给 Clip 2，
  // 零重开、零重配！
  auto g2 = mgr.acquire_active(ClipId{2}, SourceId{55}, t0 + std::chrono::milliseconds(50));
  ASSERT_TRUE(g2.has_value());
  EXPECT_EQ(g2.value().get(), raw_first);
  EXPECT_EQ(rec.log.size(), std::size_t{1});
  EXPECT_EQ(rec.log[0]->open_calls, 1);
  EXPECT_EQ(rec.log[0]->configure_calls, 1);
  EXPECT_EQ(rec.log[0]->handoff_calls, 1);
  EXPECT_EQ(mgr.stats().same_source_handoffs, std::uint64_t{1});
  EXPECT_EQ(mgr.state_of(ClipId{1}), ClipSessionState::cold);
  EXPECT_EQ(mgr.state_of(ClipId{2}), ClipSessionState::active);
}

TEST(ClipSessionManager, OverlapTwoStagePrewarmL0ThenCommitWindowL1AndZeroRebuildActivate) {
  SessionRecorder rec;
  ClipSessionManagerConfig cfg;
  cfg.soft_max_decoders = 1;
  cfg.overlap_commit_window = std::chrono::milliseconds(400);
  ClipSessionManager mgr(cfg, rec.factory());

  const auto t0 = ClipSessionManager::WallClock::now();
  // 先占满 1 路 active。
  auto g_active = mgr.acquire_active(ClipId{1}, SourceId{10}, t0);
  ASSERT_TRUE(g_active.has_value());

  // 1. 远期窗口（dist = 1500ms > 400ms）：交叠转场只开 L0 容器，绝不占解码器防抖动浪费。
  ClipPrewarmTarget target{ClipId{2}, SourceId{20}, ms(1500), /*is_overlap_transition=*/true};
  mgr.sync_window(t0, ms(0), +1, {target}, /*keyframe_scrub_mode=*/false);
  EXPECT_EQ(mgr.state_of(ClipId{2}), ClipSessionState::warm_l0);
  EXPECT_EQ(mgr.stats().warm_l0_containers, std::size_t{1});
  EXPECT_EQ(mgr.stats().warm_l1_decoders, std::size_t{0});
  ASSERT_EQ(rec.log.size(), std::size_t{2});
  EXPECT_EQ(rec.log[1]->open_calls, 1);
  EXPECT_EQ(rec.log[1]->configure_calls, 0);

  // 2. 进入必达窗口（dist = 300ms <= 400ms）：原地保留已打开容器，升级到受保护 L1（允许超发）。
  mgr.sync_window(t0, ms(1200), +1, {target}, /*keyframe_scrub_mode=*/false);
  EXPECT_EQ(mgr.state_of(ClipId{2}), ClipSessionState::warm_l1);
  EXPECT_EQ(rec.log[1]->open_calls, 1);
  EXPECT_EQ(rec.log[1]->configure_calls, 1);

  // 3. 真正跨入转场激活：命中预热，零重开零重配！
  auto g2 = mgr.acquire_active(ClipId{2}, SourceId{20}, t0);
  ASSERT_TRUE(g2.has_value());
  EXPECT_EQ(rec.log[1]->open_calls, 1);
  EXPECT_EQ(rec.log[1]->configure_calls, 1);
  EXPECT_EQ(mgr.stats().prewarm_hits, std::uint64_t{1});
}

TEST(ClipSessionManager, SuppressesPrewarmDuringFastScrubAndEvictsByLruAndTtl) {
  SessionRecorder rec;
  ClipSessionManagerConfig cfg;
  cfg.soft_max_decoders = 2;
  cfg.cooldown_ttl = std::chrono::milliseconds(1000);
  ClipSessionManager mgr(cfg, rec.factory());

  const auto t0 = ClipSessionManager::WallClock::now();
  // 高速 keyframe Scrub：抑制投机预热，不得产生预热风暴。
  mgr.sync_window(t0, ms(0), +1,
                  {ClipPrewarmTarget{ClipId{10}, SourceId{100}, ms(500), false}},
                  /*keyframe_scrub_mode=*/true);
  EXPECT_EQ(mgr.state_of(ClipId{10}), ClipSessionState::cold);
  EXPECT_TRUE(rec.log.empty());

  // 正常打开 2 个会话进入 cooldown 后再开第 3 个：按 LRU 驱逐最老的 Clip 1。
  {
    auto g1 = mgr.acquire_active(ClipId{1}, SourceId{101}, t0);
    ASSERT_TRUE(g1.has_value());
  }
  {
    auto g2 = mgr.acquire_active(ClipId{2}, SourceId{102}, t0 + std::chrono::milliseconds(100));
    ASSERT_TRUE(g2.has_value());
  }
  // 刷新 Clip 2 使其比 Clip 1 更新。
  {
    auto g2_again = mgr.acquire_active(ClipId{2}, SourceId{102}, t0 + std::chrono::milliseconds(200));
    ASSERT_TRUE(g2_again.has_value());
  }
  auto g3 = mgr.acquire_active(ClipId{3}, SourceId{103}, t0 + std::chrono::milliseconds(300));
  ASSERT_TRUE(g3.has_value());
  EXPECT_EQ(mgr.state_of(ClipId{1}), ClipSessionState::cold);
  EXPECT_EQ(rec.log[0]->close_calls, 1);
  EXPECT_EQ(mgr.stats().evictions, std::uint64_t{1});
  g3.value().release();

  // 超过 cooldown_ttl（1000ms）后 gc_expired 自动回收所有空闲会话。
  const std::size_t closed = mgr.gc_expired(ClipSessionManager::WallClock::now() +
                                            std::chrono::milliseconds(2000));
  EXPECT_EQ(closed, std::size_t{2});
  EXPECT_EQ(mgr.stats().total_open_decoders(), std::size_t{0});
}

TEST(ClipSessionManager, DryRunRenderPlanFeedsPrewarmEndToEnd) {
  Timeline tl;
  Clip c1;
  c1.id = 1;
  c1.track = 0;
  c1.source = 101;
  c1.timeline_start = ms(0);
  c1.source_out = ms(3000);
  ASSERT_TRUE(tl.add_clip(c1).ok());

  Clip c2;
  c2.id = 2;
  c2.track = 1;
  c2.source = 202;
  c2.timeline_start = ms(4000);
  c2.source_out = ms(3000);
  ASSERT_TRUE(tl.add_clip(c2).ok());

  SequenceSpec spec;
  spec.timeline = &tl;

  SessionRecorder rec;
  ClipSessionManagerConfig cfg;
  cfg.soft_max_decoders = 4;
  ClipSessionManager mgr(cfg, rec.factory());

  // 模拟播放头在 2.5s：用 5 行 Dry-Run 代码在 2.5s + 2.0s = 4.5s 跑一次 build_render_plan，
  // 精准发现前方 Track 1 的 Clip 2 并提前推入 warm_l1！
  const auto future = mediaflow::core::build_render_plan(spec, ms(4500));
  std::vector<ClipPrewarmTarget> targets;
  for (const auto& dec : mediaflow::core::extract_decode_targets(future)) {
    targets.push_back(ClipPrewarmTarget{dec.clip_id, dec.source_id, ms(4000),
                                        dec.is_overlap_transition});
  }
  mgr.sync_window(ClipSessionManager::WallClock::now(), ms(2500), +1, targets, false);

  EXPECT_EQ(mgr.state_of(ClipId{1}), ClipSessionState::cold);
  EXPECT_EQ(mgr.state_of(ClipId{2}), ClipSessionState::warm_l1);
  EXPECT_EQ(mgr.stats().warm_l1_decoders, std::size_t{1});
}

TEST(ClipSessionManager, IdleCooldownCapProtectsActiveNowAndEvictsOldestIdle) {
  SessionRecorder rec;
  ClipSessionManagerConfig cfg;
  cfg.soft_max_decoders = 12;
  cfg.max_idle_cooldown_sessions = 1;
  cfg.cooldown_ttl = std::chrono::milliseconds(10000);
  ClipSessionManager mgr(cfg, rec.factory());

  const auto t0 = ClipSessionManager::WallClock::now();
  // 激活 3 个异源片段后释放进入 cooldown（模拟当前帧仅 Clip 3 在播，Clip 1/2 已离开播放头）。
  {
    auto g1 = mgr.acquire_active(ClipId{1}, SourceId{101}, t0);
    ASSERT_TRUE(g1.has_value());
  }
  {
    auto g2 = mgr.acquire_active(ClipId{2}, SourceId{102}, t0 + std::chrono::milliseconds(10));
    ASSERT_TRUE(g2.has_value());
  }
  {
    auto g3 = mgr.acquire_active(ClipId{3}, SourceId{103}, t0 + std::chrono::milliseconds(20));
    ASSERT_TRUE(g3.has_value());
  }
  EXPECT_EQ(mgr.stats().cooldown_decoders, std::size_t{3});

  // 传入 active_now_clips = {3}：Clip 3 受保护不计入闲置槽，
  // 其余 2 个闲置 cooldown（Clip 1 / Clip 2）超过 max_idle_cooldown_sessions=1，
  // 最老的 Clip 1 被立即回收，Clip 2（保留 1 个闲置备用槽）与 Clip 3（当前帧活跃）保留！
  mgr.sync_window(t0 + std::chrono::milliseconds(50), ms(5000), +1, {}, false, {ClipId{3}});
  EXPECT_EQ(mgr.state_of(ClipId{1}), ClipSessionState::cold);
  EXPECT_EQ(mgr.state_of(ClipId{2}), ClipSessionState::cooldown);
  EXPECT_EQ(mgr.state_of(ClipId{3}), ClipSessionState::cooldown);
  EXPECT_EQ(mgr.stats().cooldown_decoders, std::size_t{2});
}
