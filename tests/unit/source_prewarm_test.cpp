// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#include <chrono>
#include <cstdint>
#include <memory>
#include <utility>
#include <vector>

#include "mediaflow/core/error.hpp"
#include "mediaflow/pipeline/session_budget.hpp"
#include "mediaflow/pipeline/source_prewarm.hpp"
#include "support/test_framework.hpp"

namespace {

namespace core = mediaflow::core;

using mediaflow::pipeline::DecodeSessionBudget;
using mediaflow::pipeline::IPrewarmSession;
using mediaflow::pipeline::PrewarmLevel;
using mediaflow::pipeline::PrewarmRequest;
using mediaflow::pipeline::SessionClass;
using mediaflow::pipeline::SourcePrewarmController;

std::chrono::nanoseconds ms(std::int64_t value) {
  return std::chrono::milliseconds(value);
}

// 统计计数器独立于会话实例存在：会话被撤销销毁后，测试仍能读取调用次数。
struct CallCounters {
  int open_calls = 0;
  int configure_calls = 0;
  int close_calls = 0;
  int decode_calls = 0;
};

// 记录 L0/L1 调用；decode_calls 在预热路径上必须保持 0（无 token 不解帧）。
class FakePrewarmSession final : public IPrewarmSession {
 public:
  explicit FakePrewarmSession(CallCounters& counters) : counters_(counters) {}

  core::Status open_container() override {
    ++counters_.open_calls;
    return {};
  }

  core::Status configure_decoder() override {
    ++counters_.configure_calls;
    return {};
  }

  void close() noexcept override { ++counters_.close_calls; }

  void decode_for_test() { ++counters_.decode_calls; }

 private:
  CallCounters& counters_;
};

PrewarmRequest request(std::int64_t boundary_ms, std::int64_t now_ms,
                       PrewarmLevel level = PrewarmLevel::decoder) {
  PrewarmRequest result;
  result.boundary = ms(boundary_ms);
  result.now = ms(now_ms);
  result.level = level;
  return result;
}

struct SessionLog {
  std::vector<std::unique_ptr<CallCounters>> counters;

  SourcePrewarmController::SessionFactory factory() {
    return [this]() -> std::unique_ptr<IPrewarmSession> {
      auto created = std::make_unique<CallCounters>();
      counters.push_back(std::move(created));
      return std::make_unique<FakePrewarmSession>(*counters.back());
    };
  }
};

}  // namespace

TEST(DecodeSessionBudget, ExposesWatermarksAndRevokesPrewarmForTransitions) {
  DecodeSessionBudget budget(4);
  SessionLog log;
  SourcePrewarmController controller(budget, log.factory(), ms(5000));

  const auto prewarmed = controller.prewarm(request(1000, 0));
  ASSERT_EQ(prewarmed.achieved, PrewarmLevel::decoder);
  ASSERT_EQ(log.counters.size(), 1u);
  EXPECT_EQ(log.counters[0]->open_calls, 1);
  EXPECT_EQ(log.counters[0]->configure_calls, 1);
  EXPECT_EQ(budget.watermarks().prewarmed, 1u);

  // 两条轨道各需两路转场会话：预算不足时撤销预热，转场会话全部保留。
  std::vector<DecodeSessionBudget::Lease> first = controller.reserve_transition_pair();
  ASSERT_EQ(first.size(), 2u);
  std::vector<DecodeSessionBudget::Lease> second = controller.reserve_transition_pair();
  ASSERT_EQ(second.size(), 2u);

  EXPECT_EQ(budget.watermarks().active, 4u);
  EXPECT_EQ(budget.watermarks().prewarmed, 0u);
  EXPECT_EQ(budget.watermarks().budget, 4u);
  EXPECT_EQ(controller.level_at(ms(1000)), PrewarmLevel::none);
  EXPECT_EQ(log.counters[0]->close_calls, 1);
  EXPECT_TRUE(first[0].valid() && first[1].valid());
  EXPECT_TRUE(second[0].valid() && second[1].valid());
  EXPECT_EQ(log.counters[0]->decode_calls, 0);
}

TEST(DecodeSessionBudget, ThumbnailNeverEvictsPrewarmOrTransitions) {
  DecodeSessionBudget budget(1);
  const auto prewarm = budget.acquire(SessionClass::prewarm);
  ASSERT_TRUE(prewarm.has_value());

  const auto thumbnail = budget.acquire(SessionClass::thumbnail);
  EXPECT_FALSE(thumbnail.has_value());
  EXPECT_EQ(thumbnail.error(), core::ErrorCode::no_slot);
  EXPECT_EQ(budget.watermarks().prewarmed, 1u);

  // 播放可以撤销预热。
  const auto playback = budget.acquire(SessionClass::playback);
  ASSERT_TRUE(playback.has_value());
  EXPECT_EQ(budget.watermarks().prewarmed, 0u);
  EXPECT_FALSE(prewarm.value().valid());
}

TEST(SourcePrewarm, KeepsNearestBoundaryAndDegradesFartherRequest) {
  DecodeSessionBudget budget(1);
  SessionLog log;
  SourcePrewarmController controller(budget, log.factory(), ms(5000));

  ASSERT_EQ(controller.prewarm(request(200, 0)).achieved, PrewarmLevel::decoder);

  // 更近的边界可以撤销更远的预热并占用会话。
  const auto nearer = controller.prewarm(request(100, 0));
  EXPECT_EQ(nearer.achieved, PrewarmLevel::decoder);
  EXPECT_TRUE(nearer.revoked_other);
  EXPECT_FALSE(nearer.degraded);
  EXPECT_EQ(controller.level_at(ms(200)), PrewarmLevel::none);
  EXPECT_EQ(controller.level_at(ms(100)), PrewarmLevel::decoder);
  ASSERT_EQ(log.counters.size(), 2u);
  EXPECT_EQ(log.counters[0]->close_calls, 1);

  // 更远的边界不能挤掉更近的预热：只达成 L0。
  const auto farther = controller.prewarm(request(300, 0));
  EXPECT_EQ(farther.achieved, PrewarmLevel::container);
  EXPECT_TRUE(farther.degraded);
  EXPECT_FALSE(farther.revoked_other);
  EXPECT_EQ(controller.level_at(ms(100)), PrewarmLevel::decoder);
  EXPECT_EQ(controller.level_at(ms(300)), PrewarmLevel::container);
  EXPECT_EQ(budget.watermarks().prewarmed, 1u);

  for (const auto& counters : log.counters) {
    EXPECT_EQ(counters->decode_calls, 0);
  }
}

TEST(SourcePrewarm, RejectsOutOfWindowAndPastBoundaries) {
  DecodeSessionBudget budget(4);
  SessionLog log;
  SourcePrewarmController controller(budget, log.factory(), ms(1000));

  EXPECT_EQ(controller.prewarm(request(5000, 0)).achieved, PrewarmLevel::none);
  EXPECT_EQ(controller.prewarm(request(0, 100)).achieved, PrewarmLevel::none);
  EXPECT_TRUE(log.counters.empty());
  EXPECT_EQ(controller.count(), 0u);
}

TEST(SourcePrewarm, DegradesToL0WhenBudgetIsZero) {
  DecodeSessionBudget budget(0);
  SessionLog log;
  SourcePrewarmController controller(budget, log.factory(), ms(5000));

  const auto outcome = controller.prewarm(request(100, 0));
  EXPECT_EQ(outcome.achieved, PrewarmLevel::container);
  EXPECT_TRUE(outcome.degraded);
  ASSERT_EQ(log.counters.size(), 1u);
  EXPECT_EQ(log.counters[0]->open_calls, 1);
  EXPECT_EQ(log.counters[0]->configure_calls, 0);
  EXPECT_EQ(budget.watermarks().prewarmed, 0u);
}

TEST(SourcePrewarm, CancelClosesSessionsAndReleasesBudget) {
  DecodeSessionBudget budget(4);
  SessionLog log;
  SourcePrewarmController controller(budget, log.factory(), ms(5000));

  ASSERT_EQ(controller.prewarm(request(100, 0)).achieved, PrewarmLevel::decoder);
  ASSERT_EQ(controller.prewarm(request(200, 0)).achieved, PrewarmLevel::decoder);
  ASSERT_EQ(budget.watermarks().prewarmed, 2u);

  controller.cancel(ms(200));
  EXPECT_EQ(controller.level_at(ms(200)), PrewarmLevel::none);
  EXPECT_EQ(log.counters[1]->close_calls, 1);
  EXPECT_EQ(budget.watermarks().prewarmed, 1u);

  controller.cancel_all();
  EXPECT_EQ(controller.count(), 0u);
  EXPECT_EQ(log.counters[0]->close_calls, 1);
  EXPECT_EQ(budget.watermarks().prewarmed, 0u);
}

TEST(DecodeSessionBudget, MandatoryOvershootEvictsPrewarmAndAccountsTruthfully) {
  DecodeSessionBudget budget(2);
  const auto prewarm = budget.acquire(SessionClass::prewarm);
  ASSERT_TRUE(prewarm.has_value());

  auto p1 = budget.acquire(SessionClass::playback, /*allow_overshoot=*/true);
  auto p2 = budget.acquire(SessionClass::playback, /*allow_overshoot=*/true);
  ASSERT_TRUE(p1.has_value() && p2.has_value());
  EXPECT_FALSE(prewarm.value().valid());
  EXPECT_EQ(budget.watermarks().prewarmed, 0u);
  EXPECT_EQ(budget.watermarks().active, 2u);

  // 超预算时，必选 playback / transition 仍允许超发并如实记账；prewarm / thumbnail 严格封顶。
  auto p3 = budget.acquire(SessionClass::playback, /*allow_overshoot=*/true);
  auto t1 = budget.acquire(SessionClass::overlap_transition, /*allow_overshoot=*/true);
  ASSERT_TRUE(p3.has_value() && t1.has_value());
  EXPECT_EQ(budget.watermarks().active, 4u);
  EXPECT_EQ(budget.watermarks().budget, 2u);

  const auto blocked_prewarm = budget.acquire(SessionClass::prewarm, /*allow_overshoot=*/true);
  EXPECT_FALSE(blocked_prewarm.has_value());
  EXPECT_EQ(blocked_prewarm.error(), core::ErrorCode::no_slot);

  const auto blocked_thumb = budget.acquire(SessionClass::thumbnail, /*allow_overshoot=*/true);
  EXPECT_FALSE(blocked_thumb.has_value());
  EXPECT_EQ(blocked_thumb.error(), core::ErrorCode::no_slot);

  // 释放 1 路后仍有 3 >= 2，prewarm 仍不可进入。
  t1.value().release();
  EXPECT_EQ(budget.watermarks().active, 3u);
  EXPECT_FALSE(budget.acquire(SessionClass::prewarm).has_value());

  // 降回预算以下后恢复可用。
  p3.value().release();
  p2.value().release();
  EXPECT_EQ(budget.watermarks().active, 1u);
  EXPECT_TRUE(budget.acquire(SessionClass::prewarm).has_value());
}

TEST(DecodeSessionBudget, PromotesPrewarmInPlaceAndProtectsFromEviction) {
  DecodeSessionBudget budget(2);
  auto prewarm = budget.acquire(SessionClass::prewarm);
  ASSERT_TRUE(prewarm.has_value());
  EXPECT_EQ(budget.watermarks().prewarmed, 1u);
  EXPECT_EQ(budget.watermarks().active, 1u);

  // 原地升级为 transition：不释放重建、不被后续 revoke_prewarmed 踢掉。
  ASSERT_TRUE(budget.promote(prewarm.value(), SessionClass::overlap_transition));
  EXPECT_EQ(prewarm.value().session_class(), SessionClass::overlap_transition);
  EXPECT_EQ(budget.watermarks().prewarmed, 0u);
  EXPECT_EQ(budget.watermarks().active, 1u);

  EXPECT_EQ(budget.revoke_prewarmed(), 0u);
  EXPECT_TRUE(prewarm.value().valid());
  EXPECT_EQ(budget.watermarks().active, 1u);

  // 不可降级或同级升级。
  EXPECT_FALSE(budget.promote(prewarm.value(), SessionClass::playback));
  EXPECT_FALSE(budget.promote(prewarm.value(), SessionClass::overlap_transition));

  prewarm.value().release();
  EXPECT_EQ(budget.watermarks().active, 0u);
}

TEST(SourcePrewarm, SupportsReverseDirectionLookaheadAndFartherEviction) {
  DecodeSessionBudget budget(1);
  SessionLog log;
  SourcePrewarmController controller(budget, log.factory(), ms(1000));

  // 反向播放/拖动（now=5000ms, dir=-1）：boundary > now 已过不预热；boundary <= now 在窗口内预热。
  PrewarmRequest past = request(5500, 5000);
  past.direction = -1;
  EXPECT_EQ(controller.prewarm(past).achieved, PrewarmLevel::none);

  PrewarmRequest farther_back = request(4200, 5000);
  farther_back.direction = -1;
  ASSERT_EQ(controller.prewarm(farther_back).achieved, PrewarmLevel::decoder);

  // 更近的反向边界（4800ms）踢掉更远的反向边界（4200ms）。
  PrewarmRequest nearer_back = request(4800, 5000);
  nearer_back.direction = -1;
  const auto outcome = controller.prewarm(nearer_back);
  EXPECT_EQ(outcome.achieved, PrewarmLevel::decoder);
  EXPECT_TRUE(outcome.revoked_other);
  EXPECT_EQ(controller.level_at(ms(4200)), PrewarmLevel::none);
  EXPECT_EQ(controller.level_at(ms(4800)), PrewarmLevel::decoder);
}

TEST(SourcePrewarm, TransitionPairOvershootsByDefaultWhenBudgetFull) {
  DecodeSessionBudget budget(2);
  SessionLog log;
  SourcePrewarmController controller(budget, log.factory(), ms(5000));

  auto p1 = budget.acquire(SessionClass::playback);
  auto p2 = budget.acquire(SessionClass::playback);
  ASSERT_TRUE(p1.has_value() && p2.has_value());

  // 严格模式下拿不满 2 路会回滚；默认必发模式下超发 2 路且真实记账。
  EXPECT_TRUE(controller.reserve_transition_pair(/*allow_overshoot=*/false).empty());
  EXPECT_EQ(budget.watermarks().active, 2u);

  auto pair = controller.reserve_transition_pair();
  ASSERT_EQ(pair.size(), 2u);
  EXPECT_EQ(budget.watermarks().active, 4u);
  pair.clear();
  EXPECT_EQ(budget.watermarks().active, 2u);
}
