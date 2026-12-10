// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-MediaFlowEditor-Commercial

#include <chrono>
#include <string>
#include <thread>
#include <vector>

#include "mediaflow/core/error.hpp"
#include "mediaflow/core/runtime/lifecycle.hpp"
#include "mediaflow/core/runtime/token_admission.hpp"
#include "support/test_framework.hpp"

namespace {

using mediaflow::core::ErrorCode;
using mediaflow::core::Expected;
using mediaflow::core::LifecycleParticipant;
using mediaflow::core::LifecycleState;
using mediaflow::core::ModuleLifecycle;
using mediaflow::core::RecyclePhase;
using mediaflow::core::Status;
using mediaflow::core::VideoToken;
using mediaflow::core::TokenAdmission;

class RecordingParticipant final : public LifecycleParticipant {
 public:
  Status prepare() override {
    ++prepare_calls;
    return prepare_result;
  }

  void shutdown() noexcept override { ++shutdown_calls; }

  Status prepare_result;
  int prepare_calls = 0;
  int shutdown_calls = 0;
};

VideoToken make_token(mediaflow::core::TokenId id) {
  VideoToken token;
  token.context.id = id;
  return token;
}

}  // namespace

TEST(ModuleLifecycle, PrepareIsIdempotentAndShutdownIsSingleEntry) {
  TokenAdmission admission(2);
  ModuleLifecycle lifecycle(admission, std::chrono::milliseconds(100));
  RecordingParticipant participant;
  lifecycle.add_participant(participant);

  EXPECT_EQ(lifecycle.state(), LifecycleState::created);
  EXPECT_FALSE(lifecycle.accepts_work());

  const Status first = lifecycle.prepare();
  EXPECT_TRUE(first.ok());
  EXPECT_EQ(participant.prepare_calls, 1);
  EXPECT_EQ(lifecycle.state(), LifecycleState::ready);
  EXPECT_TRUE(lifecycle.accepts_work());

  const Status second = lifecycle.prepare();
  EXPECT_TRUE(second.ok());
  EXPECT_EQ(participant.prepare_calls, 1);
  EXPECT_EQ(participant.shutdown_calls, 0);

  EXPECT_TRUE(lifecycle.shutdown().ok());
  EXPECT_EQ(participant.shutdown_calls, 1);
  EXPECT_EQ(lifecycle.state(), LifecycleState::stopped);
  EXPECT_FALSE(lifecycle.accepts_work());

  // 重复关停不重复回收资源。
  EXPECT_TRUE(lifecycle.shutdown().ok());
  EXPECT_EQ(participant.shutdown_calls, 1);
  EXPECT_EQ(lifecycle.state(), LifecycleState::stopped);
}

TEST(ModuleLifecycle, ShutdownRecyclesExecutorsInFixedPhaseOrder) {
  TokenAdmission admission(2);
  ModuleLifecycle lifecycle(admission, std::chrono::milliseconds(100));
  std::vector<std::string> order;

  // 故意逆序注册，验证按阶段而不是按注册顺序执行。
  lifecycle.add_recycle_hook(RecyclePhase::platform_queues,
                             [&order] { order.emplace_back("platform_queue"); });
  lifecycle.add_recycle_hook(RecyclePhase::strands,
                             [&order] { order.emplace_back("strand"); });
  lifecycle.add_recycle_hook(RecyclePhase::pools,
                             [&order] { order.emplace_back("pool"); });

  EXPECT_TRUE(lifecycle.prepare().ok());
  EXPECT_TRUE(lifecycle.shutdown().ok());

  ASSERT_EQ(order.size(), static_cast<std::size_t>(3));
  EXPECT_EQ(order[0], "strand");
  EXPECT_EQ(order[1], "pool");
  EXPECT_EQ(order[2], "platform_queue");
}

TEST(ModuleLifecycle, ShutdownDrainsInFlightTokensWithoutLeak) {
  TokenAdmission admission(2);
  ModuleLifecycle lifecycle(admission, std::chrono::milliseconds(500));
  RecordingParticipant participant;
  lifecycle.add_participant(participant);
  ASSERT_TRUE(lifecycle.prepare().ok());

  Expected<TokenAdmission::Slot> slot = admission.try_acquire(make_token(1));
  ASSERT_TRUE(slot.has_value());
  EXPECT_EQ(admission.in_flight(), static_cast<std::size_t>(1));

  Status shutdown_result = ErrorCode::not_ready;
  std::thread stopper([&lifecycle, &shutdown_result] {
    shutdown_result = lifecycle.shutdown();
  });

  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(1);
  while (lifecycle.state() != LifecycleState::shutting_down &&
         std::chrono::steady_clock::now() < deadline) {
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }

  EXPECT_EQ(lifecycle.state(), LifecycleState::shutting_down);
  EXPECT_FALSE(lifecycle.accepts_work());
  EXPECT_EQ(admission.try_acquire(make_token(2)).error(), ErrorCode::shutting_down);

  // 在途 token 归还槽位后，关停才能继续排空并回收。
  slot.value().release();
  stopper.join();

  EXPECT_TRUE(shutdown_result.ok());
  EXPECT_EQ(lifecycle.state(), LifecycleState::stopped);
  EXPECT_EQ(admission.in_flight(), static_cast<std::size_t>(0));
  EXPECT_EQ(participant.shutdown_calls, 1);
}

TEST(ModuleLifecycle, DrainTimeoutKeepsAdmissionClosedAndAllowsRetry) {
  TokenAdmission admission(1);
  ModuleLifecycle lifecycle(admission, std::chrono::milliseconds(10));
  Expected<TokenAdmission::Slot> slot = admission.try_acquire(make_token(1));
  ASSERT_TRUE(slot.has_value());

  const Status timed_out = lifecycle.shutdown();
  ASSERT_FALSE(timed_out.ok());
  EXPECT_EQ(timed_out.error(), ErrorCode::timeout);
  EXPECT_EQ(lifecycle.state(), LifecycleState::created);
  EXPECT_FALSE(lifecycle.accepts_work());
  // 准入已关闭，预热不再被接受。
  EXPECT_EQ(lifecycle.prepare().error(), ErrorCode::shutting_down);

  slot.value().release();
  EXPECT_TRUE(lifecycle.shutdown().ok());
  EXPECT_EQ(lifecycle.state(), LifecycleState::stopped);
}

TEST(ModuleLifecycle, PrepareFailureRollsBackSuccessfulParticipants) {
  TokenAdmission admission(1);
  ModuleLifecycle lifecycle(admission, std::chrono::milliseconds(100));
  RecordingParticipant first;
  RecordingParticipant second;
  second.prepare_result = ErrorCode::not_ready;
  lifecycle.add_participant(first);
  lifecycle.add_participant(second);

  const Status failed = lifecycle.prepare();
  ASSERT_FALSE(failed.ok());
  EXPECT_EQ(failed.error(), ErrorCode::not_ready);
  EXPECT_EQ(lifecycle.state(), LifecycleState::created);
  EXPECT_EQ(first.prepare_calls, 1);
  EXPECT_EQ(first.shutdown_calls, 1);
  EXPECT_EQ(second.shutdown_calls, 0);

  second.prepare_result = Status{};
  EXPECT_TRUE(lifecycle.prepare().ok());
  EXPECT_EQ(lifecycle.state(), LifecycleState::ready);
  EXPECT_EQ(first.prepare_calls, 2);
  EXPECT_EQ(second.prepare_calls, 2);
}
