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
